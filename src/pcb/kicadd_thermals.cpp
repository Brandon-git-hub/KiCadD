/*
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include "pcb/kicadd_thermals.h"

#include "pcb/kicadd_new_tracks.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <unordered_set>

#include <board.h>
#include <board_design_settings.h>
#include <connectivity/connectivity_data.h>
#include <core/arraydim.h>
#include <drc/drc_engine.h>
#include <drc/drc_item.h>
#include <drc/drc_rule.h>
#include <footprint.h>
#include <netclass.h>
#include <pad.h>
#include <pcb_shape.h>
#include <pcb_track.h>
#include <zone.h>
#include <convert_basic_shapes_to_polygon.h>
#include <geometry/seg.h>
#include <geometry/shape_line_chain.h>
#include <geometry/shape_poly_set.h>

namespace kicadd::thermals
{

namespace
{

bool has( const std::vector<int>& aList, int aValue )
{
    return std::find( aList.begin(), aList.end(), aValue ) != aList.end();
}


/// Copper of the fill under the whole end of a track there: its centre and eight points round it
bool covers( const SHAPE_POLY_SET& aFill, const VECTOR2I& aAt, int aRadius )
{
    if( !aFill.Contains( aAt ) )
        return false;

    for( int i = 0; i < 8; ++i )
    {
        const double a = i * M_PI / 4;

        if( !aFill.Contains( aAt + VECTOR2I( KiROUND( aRadius * std::cos( a ) ), KiROUND( aRadius * std::sin( a ) ) ) ) )
            return false;
    }

    return true;
}

} // namespace


std::vector<STARVED> Find( BOARD* aBoard )
{
    std::vector<STARVED>        out;
    BOARD_DESIGN_SETTINGS&      bds = aBoard->GetDesignSettings();
    std::shared_ptr<DRC_ENGINE> engine = bds.m_DRCEngine;

    if( !engine || bds.GetSeverity( DRCE_STARVED_THERMAL ) == RPT_SEVERITY_IGNORE )
        return out;

    std::shared_ptr<CONNECTIVITY_DATA> conn = aBoard->GetConnectivity();
    std::map<ZONE*, std::map<PCB_LAYER_ID, ISOLATED_ISLANDS>> islands;

    for( ZONE* zone : aBoard->Zones() )
    {
        if( zone->GetIsRuleArea() || zone->IsTeardropArea() || zone->IsCopperThieving() || zone->GetNetCode() <= 0 )
            continue;

        for( PCB_LAYER_ID layer : LSET( zone->GetLayerSet() & LSET::AllCuMask() ).Seq() )
        {
            if( zone->HasFilledPolysForLayer( layer ) && zone->GetFilledPolysList( layer )->OutlineCount() )
                islands[zone][layer] = ISOLATED_ISLANDS();
        }
    }

    if( islands.empty() )
        return out;

    conn->FillIsolatedIslandsMap( islands, true );

    for( ZONE* zone : aBoard->Zones() )   // the board's order, not the pointers'
    {
        auto it = islands.find( zone );

        if( it == islands.end() )
            continue;

        for( const auto& [layer, isolated] : it->second )
        {
            const std::shared_ptr<SHAPE_POLY_SET>& fill = zone->GetFilledPolysList( layer );

            for( FOOTPRINT* fp : aBoard->Footprints() )
            {
                for( PAD* pad : fp->Pads() )
                {
                    if( pad->GetNetCode() != zone->GetNetCode() || !pad->GetBoundingBox().Intersects( zone->GetBoundingBox() )
                        || !pad->FlashLayer( layer ) )
                        continue;

                    if( engine->EvalZoneConnection( pad, zone, layer ).m_ZoneConnection != ZONE_CONNECTION::THERMAL )
                        continue;

                    DRC_CONSTRAINT least = engine->EvalRules( MIN_RESOLVED_SPOKES_CONSTRAINT, pad, zone, layer );
                    const int      gap = engine->EvalRules( THERMAL_RELIEF_GAP_CONSTRAINT, pad, zone, layer ).m_Value.Min();

                    if( least.GetSeverity() == RPT_SEVERITY_IGNORE || least.m_Value.Min() <= 0 )
                        continue;

                    STARVED s;
                    s.pad = pad;
                    s.zone = zone;
                    s.layer = layer;
                    s.wanted = least.m_Value.Min();

                    SHAPE_POLY_SET poly;
                    pad->TransformShapeToPolygon( poly, layer, gap / 2, ARC_LOW_DEF, ERROR_OUTSIDE );

                    if( !poly.OutlineCount() )
                        continue;

                    SHAPE_LINE_CHAIN& outline = poly.Outline( 0 );
                    BOX2I             box = outline.BBox();
                    int               ignored = 0;

                    for( int i = 0; i < fill->OutlineCount(); ++i )
                    {
                        std::vector<SHAPE_LINE_CHAIN::INTERSECTION> hits;
                        std::set<std::pair<int, int>>               points;
                        fill->Outline( i ).Intersect( outline, hits, true, &box );

                        for( const SHAPE_LINE_CHAIN::INTERSECTION& h : hits )
                            points.emplace( h.p.x, h.p.y );

                        if( points.size() < 2 )
                            continue;

                        if( has( isolated.m_SingleConnectionOutlines, i ) )
                            ignored += (int) points.size() / 2;
                        else
                            s.spokes += (int) points.size() / 2;
                    }

                    if( !s.spokes && !ignored )   // not joined at all: an unconnected item, not this
                        continue;

                    int own = 0;

                    if( pad->GetShape( layer ) == PAD_SHAPE::CUSTOM )
                    {
                        for( const std::shared_ptr<PCB_SHAPE>& p : pad->GetPrimitives( layer ) )
                            own += p->IsProxyItem() && p->GetShape() == SHAPE_T::SEGMENT;
                    }

                    if( own > 0 )
                    {
                        s.custom = true;
                        s.wanted = own;

                        if( s.spokes < own )
                            out.push_back( std::move( s ) );

                        continue;
                    }

                    if( s.spokes >= s.wanted )
                        continue;

                    for( PCB_TRACK* t : conn->GetConnectedTracks( pad ) )
                    {
                        if( outline.PointInside( t->GetStart() ) )
                            s.spokes += fill->Collide( t->GetEnd() );
                        else if( outline.PointInside( t->GetEnd() ) )
                            s.spokes += fill->Collide( t->GetStart() );
                    }

                    for( BOARD_CONNECTED_ITEM* item : conn->GetConnectedItems( pad, EXCLUDE_ZONES ) )
                    {
                        if( item->Type() != PCB_SHAPE_T || !item->IsOnLayer( layer ) )
                            continue;

                        const std::vector<VECTOR2I> ends = static_cast<PCB_SHAPE*>( item )->GetConnectionPoints();
                        auto from = std::find_if( ends.begin(), ends.end(), [&]( const VECTOR2I& p ) { return outline.PointInside( p ); } );

                        s.spokes += from != ends.end()
                                    && std::any_of( ends.begin(), ends.end(),
                                                    [&]( const VECTOR2I& p ) { return p != *from && fill->Collide( p ); } );
                    }

                    // only on islands: the connectivity check's business, they count
                    if( s.spokes == 0 )
                        s.spokes = ignored;

                    if( s.spokes < s.wanted )
                        out.push_back( std::move( s ) );
                }
            }
        }
    }

    return out;
}


std::string OtherPourInWay( BOARD* aBoard, const PCB_TRACK* aTrack )
{
    const std::shared_ptr<DRC_ENGINE> engine = aBoard->GetDesignSettings().m_DRCEngine;
    const bool                        via = aTrack->Type() == PCB_VIA_T;
    const SEG                         seg( aTrack->GetStart(), aTrack->GetEnd() );
    const int                         half = ( via ? static_cast<const PCB_VIA*>( aTrack )->GetWidth( F_Cu ) : aTrack->GetWidth() ) / 2;

    for( ZONE* zone : aBoard->Zones() )
    {
        if( zone->GetIsRuleArea() || zone->IsTeardropArea() || zone->GetNetCode() == aTrack->GetNetCode() )
            continue;

        for( PCB_LAYER_ID layer : LSET( zone->GetLayerSet() & aTrack->GetLayerSet() & LSET::AllCuMask() ).Seq() )
        {
            if( !zone->HasFilledPolysForLayer( layer ) )
                continue;

            int clearance = zone->GetLocalClearance().value_or( 0 );

            if( engine )
                clearance = std::max( clearance, engine->EvalRules( CLEARANCE_CONSTRAINT, aTrack, zone, layer ).m_Value.Min() );

            const std::shared_ptr<SHAPE_POLY_SET>& fill = zone->GetFilledPolysList( layer );
            const int reach = half + std::max( clearance - 5000, 0 );   // 5 um: the fill's own rounding
            bool      bad = false;

            if( !fill->BBox( reach ).Intersects( BOX2I( seg.A, seg.B - seg.A ).Normalize().Inflate( 1 ) ) )
                continue;

            if( !via )
            {
                bad = fill->Collide( seg, reach );
            }
            else if( fill->Collide( seg.A, reach ) )
            {
                // a hole in a plane is what every via makes; a pour it parts, or leaves too thin, is not
                SHAPE_POLY_SET hole;
                TransformCircleToPolygon( hole, seg.A, reach + zone->GetMinThickness(), ARC_LOW_DEF, ERROR_OUTSIDE );
                const double crumb = (double) zone->GetMinThickness() * zone->GetMinThickness();

                for( int i = 0; i < fill->OutlineCount() && !bad; ++i )
                {
                    if( !fill->Outline( i ).BBox().Intersects( hole.BBox() ) )
                        continue;

                    SHAPE_POLY_SET rest( fill->Outline( i ) );
                    rest.BooleanSubtract( hole );
                    int pieces = 0;

                    for( int k = 0; k < rest.OutlineCount(); ++k )
                        pieces += std::abs( rest.Outline( k ).Area() ) > crumb;

                    bad = pieces != 1;
                }
            }

            if( bad )
                return "the " + ( zone->GetNetCode() > 0 ? zone->GetNetname().ToStdString( wxConvUTF8 ) : std::string( "no-net" ) ) + " pour";
        }
    }

    return std::string();
}


PLAN PlanTracks( BOARD* aBoard, const std::vector<STARVED>& aPads )
{
    PLAN plan;
    plan.tracks.resize( aPads.size() );
    plan.why.resize( aPads.size() );

    BOARD_DESIGN_SETTINGS&             bds = aBoard->GetDesignSettings();
    std::shared_ptr<CONNECTIVITY_DATA> conn = aBoard->GetConnectivity();

    struct OPTION
    {
        std::unique_ptr<PCB_TRACK> track;
        int                        pad;       ///< index into aPads
        VECTOR2I                   cross;     ///< where it crosses the middle of the gap
        int64_t                    length;
        bool                       bad = false;
        std::string                by;        ///< what it would be too near
        std::vector<int>           clash;     ///< other candidates it cannot be with
    };

    std::vector<OPTION> all;

    for( int n = 0; n < (int) aPads.size(); ++n )
    {
        const STARVED& s = aPads[n];

        if( s.custom )
        {
            plan.why[n] = "the pad draws its own spokes: a track does not count as one";
            continue;
        }

        const std::shared_ptr<SHAPE_POLY_SET>& fill = s.zone->GetFilledPolysList( s.layer );
        DRC_ENGINE*    engine = bds.m_DRCEngine.get();
        const int      gap = engine->EvalRules( THERMAL_RELIEF_GAP_CONSTRAINT, s.pad, s.zone, s.layer ).m_Value.Min();
        DRC_CONSTRAINT spoke = engine->EvalRules( THERMAL_SPOKE_WIDTH_CONSTRAINT, s.pad, s.zone, s.layer );
        const VECTOR2I size = s.pad->GetSize( s.layer );
        const int      narrow = std::min( size.x, size.y );
        const NETCLASS* nc = s.pad->GetEffectiveNetClass();
        const int      track = nc && nc->HasTrackWidth() ? nc->GetTrackWidth() : bds.GetCurrentTrackWidth();

        // as wide as the pour's own spokes; the net's track width where only that fits
        std::vector<int> widths = { std::max( std::min( spoke.m_Value.Opt(), narrow ), bds.m_TrackMinWidth ) };

        if( const int less = std::max( std::min( track, narrow ), bds.m_TrackMinWidth ); less < widths[0] )
            widths.push_back( less );

        SHAPE_POLY_SET body, mid;
        s.pad->TransformShapeToPolygon( body, s.layer, 0, ARC_LOW_DEF, ERROR_INSIDE );
        s.pad->TransformShapeToPolygon( mid, s.layer, gap / 2, ARC_LOW_DEF, ERROR_OUTSIDE );

        // from the pad's centre; a long one also from nearer its ends
        std::vector<VECTOR2I> starts = { s.pad->ShapePos( s.layer ) };

        if( std::max( size.x, size.y ) > narrow * 3 / 2 && !s.pad->HasHole() )
        {
            const int off = ( std::max( size.x, size.y ) - narrow ) / 2;
            VECTOR2I  along = size.x > size.y ? VECTOR2I( off, 0 ) : VECTOR2I( 0, off );
            RotatePoint( along, s.pad->GetOrientation() );
            starts.push_back( starts[0] + along );
            starts.push_back( starts[0] - along );
        }

        const std::vector<PCB_TRACK*> there = conn->GetConnectedTracks( s.pad );
        int                           inPour = 0;

        for( const VECTOR2I& from : starts )
        {
            if( !body.Contains( from ) )
                continue;

            for( int dir = 0; dir < 8; ++dir )
            {
                const double a = dir * M_PI / 4 - s.pad->GetOrientation().AsRadians();
                const auto   at = [&]( double aDist )
                { return from + VECTOR2I( KiROUND( aDist * std::cos( a ) ), KiROUND( aDist * std::sin( a ) ) ); };

                constexpr double STEP = 25000;
                double           edge = 0, half = 0;

                while( body.Contains( at( edge ) ) )
                    edge += STEP;

                for( half = edge; mid.Contains( at( half ) ); )
                    half += STEP;

                const VECTOR2I cross = at( half );

                for( int width : widths )
                {
                    // a spoke is there already (the pour's, or a track's): nothing gained beside it
                    const VECTOR2I across( KiROUND( -std::sin( a ) * width / 2 ), KiROUND( std::cos( a ) * width / 2 ) );
                    const auto     taken = [&]( const VECTOR2I& aAt )
                    {
                        return fill->Contains( aAt )
                               || std::any_of( there.begin(), there.end(),
                                               [&]( PCB_TRACK* t ) { return t->IsOnLayer( s.layer ) && t->HitTest( aAt ); } );
                    };

                    if( taken( cross ) || taken( cross + across ) || taken( cross - across ) )
                        continue;

                    double end = half + gap / 2.0;

                    while( end <= edge + REACH && !covers( *fill, at( end ), width / 2 ) )
                        end += STEP;

                    if( end > edge + REACH )
                        continue;

                    ++inPour;
                    OPTION c;
                    c.track = std::make_unique<PCB_TRACK>( aBoard );
                    c.track->SetStart( from );
                    c.track->SetEnd( at( end ) );
                    c.track->SetWidth( width );
                    c.track->SetLayer( s.layer );
                    c.track->SetNet( s.pad->GetNet() );
                    c.pad = n;
                    c.cross = cross;
                    c.length = KiROUND( end - edge ) + ( width < widths[0] ? REACH : 0 );   // the wide ones first
                    all.push_back( std::move( c ) );
                }
            }
        }

        if( !inPour )
            plan.why[n] = "no copper of the pour within 2 mm on a side without a spoke";
    }

    // the rules, all at once
    std::vector<PCB_TRACK*> raw;

    for( const OPTION& c : all )
        raw.push_back( c.track.get() );

    if( !raw.empty() )
    {
        const std::unordered_set<const BOARD_ITEM*> none;
        NEW_TRACK_CHECK                             check( aBoard, raw, none );

        for( const NEW_TRACK_CHECK::VIOLATION& v : check.Run() )
        {
            if( v.b >= 0 )
            {
                all[v.a].clash.push_back( v.b );
                all[v.b].clash.push_back( v.a );
                continue;
            }

            all[v.a].bad = true;

            if( all[v.a].by.empty() )
                all[v.a].by = v.drc.b();
        }
    }

    std::map<int, std::string> pours;   // by pad: what a track that breaks no rule would cut

    for( OPTION& c : all )
    {
        if( c.bad )
            continue;

        c.by = OtherPourInWay( aBoard, c.track.get() );
        c.bad = !c.by.empty();

        if( c.bad )
            pours.emplace( c.pad, c.by );
    }

    std::set<int> taken;

    for( int n = 0; n < (int) aPads.size(); ++n )
    {
        std::vector<int>           mine, chosen;
        std::map<std::string, int> by;

        for( int i = 0; i < (int) all.size(); ++i )
        {
            if( all[i].pad == n )
                mine.push_back( i );
        }

        if( mine.empty() )
            continue;

        std::stable_sort( mine.begin(), mine.end(), [&]( int x, int y ) { return all[x].length < all[y].length; } );
        const int lacking = aPads[n].wanted - aPads[n].spokes;

        for( int i : mine )
        {
            const OPTION& c = all[i];

            if( (int) chosen.size() >= lacking )
                break;

            if( c.bad )
            {
                by[c.by]++;
                continue;
            }

            if( std::any_of( c.clash.begin(), c.clash.end(), [&]( int o ) { return taken.count( o ) > 0; } ) )
                continue;

            // beside one just chosen: one wide spoke, not two
            if( std::any_of( chosen.begin(), chosen.end(),
                             [&]( int o )
                             {
                                 return ( all[o].cross - c.cross ).EuclideanNorm()
                                        < ( all[o].track->GetWidth() + c.track->GetWidth() ) * 3 / 4;
                             } ) )
                continue;

            chosen.push_back( i );
        }

        if( (int) chosen.size() < lacking )
        {
            auto most = std::max_element( by.begin(), by.end(), []( const auto& a, const auto& b ) { return a.second < b.second; } );
            plan.why[n] = most == by.end() ? "room for " + std::to_string( chosen.size() ) + " of the " + std::to_string( lacking )
                                                     + " tracks it lacks"
                                           : "no room for a track to the pour: " + most->first + " in the way";

            if( auto cut = pours.find( n ); cut != pours.end() && ( most == by.end() || most->first != cut->second ) )
                plan.why[n] += ", and one would cut " + cut->second;

            continue;
        }

        for( int i : chosen )
        {
            taken.insert( i );
            plan.tracks[n].push_back( std::move( all[i].track ) );
        }
    }

    return plan;
}

} // namespace kicadd::thermals
