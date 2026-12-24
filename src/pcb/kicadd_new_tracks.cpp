/*
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include "pcb/kicadd_new_tracks.h"

#include "pcb/kicadd_route.h"   // Describe

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>

#include <board.h>
#include <board_design_settings.h>
#include <drc/drc_engine.h>
#include <drc/drc_rule.h>
#include <footprint.h>
#include <pad.h>
#include <pcb_board_outline.h>
#include <pcb_shape.h>
#include <pcb_track.h>
#include <zone.h>
#include <geometry/shape.h>
#include <geometry/shape_poly_set.h>
#include <geometry/shape_segment.h>

using namespace kicadd::board;

namespace kicadd
{

namespace
{

constexpr int CELL = 2000000;   // nm, the index's grid

std::string str( const wxString& aText )
{
    return aText.ToStdString( wxConvUTF8 );
}

int netOf( const BOARD_ITEM* aItem )
{
    return aItem->IsConnected() ? static_cast<const BOARD_CONNECTED_ITEM*>( aItem )->GetNetCode() : 0;
}

std::string describe( const BOARD_ITEM* aItem )
{
    if( aItem->IsConnected() )
        return route::Describe( static_cast<const BOARD_CONNECTED_ITEM*>( aItem ) );

    const FOOTPRINT*  fp = aItem->GetParentFootprint();
    const std::string of = fp ? " of " + str( fp->GetReference() ) : std::string();

    if( aItem->IsOnLayer( Edge_Cuts ) )
        return "board edge" + of;

    return "copper drawing" + of;
}

} // namespace


struct NEW_TRACK_CHECK::IMPL
{
    struct ENTRY
    {
        BOARD_ITEM* item;
        BOX2I       box;
        int         index;   ///< new items: theirs; -1: on the board
    };

    BOARD*                       board;
    BOARD_DESIGN_SETTINGS&       bds;
    DRC_ENGINE*                  engine;
    int                          epsilon;
    int                          reach = 0;    ///< no rule looks further than this
    LSET                         copper;
    const std::vector<PCB_TRACK*>& fresh;

    std::vector<ENTRY>                           entries;
    std::unordered_map<int64_t, std::vector<int>> cells;
    std::vector<unsigned>                        stamp;
    unsigned                                     epoch = 0;

    struct KEEPOUT
    {
        const ZONE*    zone;
        SHAPE_POLY_SET area;   ///< a hair smaller: touching its border is outside
    };

    std::vector<KEEPOUT> keepouts;
    bool                 hasOutline = false;

    using SINK = std::function<void( DrcType, int aB, const BOARD_ITEM* aOther, const std::string& aWhat, PCB_LAYER_ID,
                                     int aRequired, int aActual, const VECTOR2I& )>;

    IMPL( BOARD* aBoard, const std::vector<PCB_TRACK*>& aNew, const std::unordered_set<const BOARD_ITEM*>& aGone ) :
            board( aBoard ), bds( aBoard->GetDesignSettings() ), engine( bds.m_DRCEngine.get() ),
            epsilon( bds.GetDRCEpsilon() ), copper( LSET::AllCuMask( aBoard->GetCopperLayerCount() ) ), fresh( aNew )
    {
        reach = std::max( bds.GetBiggestClearanceValue(), bds.m_HoleToHoleMin );

        for( DRC_CONSTRAINT_T type : { CLEARANCE_CONSTRAINT, HOLE_CLEARANCE_CONSTRAINT, HOLE_TO_HOLE_CONSTRAINT,
                                       EDGE_CLEARANCE_CONSTRAINT } )
        {
            DRC_CONSTRAINT worst;

            if( engine && engine->QueryWorstConstraint( type, worst ) )
                reach = std::max( reach, worst.GetValue().Min() );
        }

        for( FOOTPRINT* fp : board->Footprints() )
        {
            for( PAD* pad : fp->Pads() )
            {
                if( pad->HasHole() || ( pad->GetLayerSet() & copper ).any() )
                    add( pad, -1 );
            }

            for( BOARD_ITEM* item : fp->GraphicalItems() )
                addDrawing( item );
        }

        for( BOARD_ITEM* item : board->Drawings() )
            addDrawing( item );

        for( PCB_TRACK* t : board->Tracks() )
        {
            if( !aGone.count( t ) )
                add( t, -1 );
        }

        for( size_t i = 0; i < fresh.size(); ++i )
            add( fresh[i], (int) i );

        stamp.assign( entries.size(), 0 );

        for( ZONE* zone : board->Zones() )
            addKeepout( zone );

        for( FOOTPRINT* fp : board->Footprints() )
        {
            for( ZONE* zone : fp->Zones() )
                addKeepout( zone );
        }

        if( !board->BoardOutline()->HasOutline() )
            board->UpdateBoardOutline();

        hasOutline = board->BoardOutline()->HasOutline();
    }

    void addDrawing( BOARD_ITEM* aItem )
    {
        if( ( aItem->GetLayerSet() & copper ).any()
            || ( aItem->Type() == PCB_SHAPE_T && aItem->IsOnLayer( Edge_Cuts ) ) )
            add( aItem, -1 );
    }

    void addKeepout( const ZONE* aZone )
    {
        if( !aZone->GetIsRuleArea() || !( aZone->GetDoNotAllowTracks() || aZone->GetDoNotAllowVias() ) )
            return;

        SHAPE_POLY_SET area = aZone->GetBoardOutline();
        area.Fracture();
        area.Deflate( std::max( epsilon, 1 ), CORNER_STRATEGY::ALLOW_ACUTE_CORNERS, ARC_LOW_DEF );
        keepouts.push_back( { aZone, std::move( area ) } );
    }

    void add( BOARD_ITEM* aItem, int aIndex )
    {
        const int   n = (int) entries.size();
        const BOX2I box = aItem->GetBoundingBox();
        entries.push_back( { aItem, box, aIndex } );
        eachCell( box, [&]( int64_t aKey ) { cells[aKey].push_back( n ); } );
    }

    template <typename FN>
    static void eachCell( const BOX2I& aBox, FN aFn )
    {
        auto cell = []( int aV ) { return (int64_t) std::floor( (double) aV / CELL ); };

        for( int64_t y = cell( aBox.GetTop() ); y <= cell( aBox.GetBottom() ); ++y )
        {
            for( int64_t x = cell( aBox.GetLeft() ); x <= cell( aBox.GetRight() ); ++x )
                aFn( ( y << 32 ) ^ ( x & 0xffffffff ) );
        }
    }

    /// aFn( entry ) for each item whose box is within reach of aBox; false ends it
    template <typename FN>
    void visit( const BOX2I& aBox, FN aFn )
    {
        const BOX2I box = aBox.GetInflated( reach );
        bool        go = true;
        ++epoch;

        eachCell( box,
                  [&]( int64_t aKey )
                  {
                      auto it = go ? cells.find( aKey ) : cells.end();

                      if( it == cells.end() )
                          return;

                      for( int n : it->second )
                      {
                          if( stamp[n] == epoch )
                              continue;

                          stamp[n] = epoch;

                          if( entries[n].box.Intersects( box ) && !( go = aFn( entries[n] ) ) )
                              return;
                      }
                  } );
    }

    int sub( int aClearance ) const { return std::max( 0, aClearance - epsilon ); }

    static bool measure( const SHAPE* aA, const SHAPE* aB, int aWithin, int& aActual, VECTOR2I& aPos )
    {
        if( !aA->Collide( aB, aWithin, &aActual, &aPos ) )
            return false;

        // inside a rectangle KiCad gives the distance to its edge: overlapping is 0
        if( aActual > 0 && aA->Collide( aB, 0 ) )
            aActual = 0;

        return true;
    }

    /// The copper of aItem on aLayer, or its hole where a pad has none there (aHoleOnly)
    static std::shared_ptr<SHAPE> copperOn( BOARD_ITEM* aItem, PCB_LAYER_ID aLayer, bool& aHoleOnly )
    {
        aHoleOnly = false;

        if( aItem->Type() == PCB_PAD_T && !static_cast<PAD*>( aItem )->FlashLayer( aLayer ) )
        {
            aHoleOnly = static_cast<PAD*>( aItem )->GetAttribute() == PAD_ATTRIB::NPTH;
            return aItem->GetEffectiveHoleShape( aLayer, HOLE_CLEARANCE_CONSTRAINT );
        }

        return aItem->GetEffectiveShape( aLayer );
    }

    static std::shared_ptr<SHAPE_SEGMENT> holeOf( const BOARD_ITEM* aItem, PCB_LAYER_ID aLayer )
    {
        if( aItem->Type() == PCB_VIA_T ? !aItem->GetLayerSet().Contains( aLayer ) : !aItem->HasHole() )
            return nullptr;

        return aItem->GetEffectiveHoleShape( aLayer, HOLE_CLEARANCE_CONSTRAINT );
    }

    /// New item aTrack against one other: copper, holes, or the board edge
    void pair( PCB_TRACK* aTrack, const ENTRY& aOther, const SINK& aSink )
    {
        BOARD_ITEM* other = aOther.item;

        if( other->Type() == PCB_SHAPE_T && other->IsOnLayer( Edge_Cuts ) )
        {
            edge( aTrack, static_cast<PCB_SHAPE*>( other ), aSink );
            return;
        }

        const bool sameNet = aTrack->GetNetCode() > 0 && aTrack->GetNetCode() == netOf( other );

        if( !sameNet )
        {
            bool copperSaid = false, holeSaid = false;

            for( PCB_LAYER_ID layer : LSET( aTrack->GetLayerSet() & copper ).Seq() )
            {
                const bool npth = other->Type() == PCB_PAD_T && static_cast<PAD*>( other )->GetAttribute() == PAD_ATTRIB::NPTH;

                if( !npth && !other->IsOnLayer( layer ) )
                    continue;

                bool                   holeOnly = false;
                std::shared_ptr<SHAPE> mine = aTrack->GetEffectiveShape( layer );
                std::shared_ptr<SHAPE> theirs = copperOn( other, layer, holeOnly );

                if( mine && theirs && !holeOnly && !copperSaid && mine->Collide( theirs.get(), reach ) )
                {
                    DRC_CONSTRAINT c = engine->EvalRules( CLEARANCE_CONSTRAINT, aTrack, other, layer );
                    const int      need = c.GetValue().Min();
                    int            actual = 0;
                    VECTOR2I       pos;

                    if( c.GetSeverity() != RPT_SEVERITY_IGNORE && need > 0
                        && measure( mine.get(), theirs.get(), sub( need ), actual, pos )
                        && !engine->IsNetTieExclusion( aTrack->GetNetCode(), layer, pos, other ) )
                    {
                        aSink( actual == 0 ? DT_SHORT : DT_CLEARANCE, aOther.index, other, "", layer, need, actual, pos );
                        copperSaid = true;
                    }
                }

                // copper to the other's hole, both ways; a copper violation of the pair says enough
                for( int side = 0; side < 2 && !holeSaid && !copperSaid; ++side )
                {
                    BOARD_ITEM*                    from = side ? other : aTrack;
                    BOARD_ITEM*                    to = side ? static_cast<BOARD_ITEM*>( aTrack ) : other;
                    std::shared_ptr<SHAPE>         cu = side ? theirs : mine;
                    std::shared_ptr<SHAPE_SEGMENT> hole = holeOf( to, layer );

                    if( !hole || !cu || ( side && holeOnly ) || !cu->Collide( hole.get(), reach ) )
                        continue;

                    DRC_CONSTRAINT c = engine->EvalRules( HOLE_CLEARANCE_CONSTRAINT, to, from, layer );
                    const int      need = c.GetValue().Min();
                    int            actual = 0;
                    VECTOR2I       pos;

                    if( c.GetSeverity() == RPT_SEVERITY_IGNORE || !measure( cu.get(), hole.get(), sub( need ), actual, pos )
                        || engine->IsNetTieExclusion( netOf( aTrack ), layer, hole->Centre(), other ) )
                        continue;

                    aSink( DT_HOLE_CLEARANCE, aOther.index, other, "", layer, need, actual, pos );
                    holeSaid = true;
                }
            }
        }

        // drill to drill, whatever the nets
        if( aTrack->Type() == PCB_VIA_T && other->HasDrilledHole() )
        {
            std::shared_ptr<SHAPE_SEGMENT> a = aTrack->GetEffectiveHoleShape(), b = other->GetEffectiveHoleShape();
            DRC_CONSTRAINT c = engine->EvalRules( HOLE_TO_HOLE_CONSTRAINT, aTrack, other, UNDEFINED_LAYER );
            const int      need = std::max( c.GetValue().Min(), bds.m_HoleToHoleMin );
            int            actual = 0;
            VECTOR2I       pos;

            if( a && b && c.GetSeverity() != RPT_SEVERITY_IGNORE && a->Collide( b.get(), sub( need ), &actual, &pos ) )
                aSink( DT_HOLE_TO_HOLE, aOther.index, other, "", UNDEFINED_LAYER, need, actual, pos );
        }
    }

    void edge( PCB_TRACK* aTrack, PCB_SHAPE* aEdge, const SINK& aSink )
    {
        const PCB_LAYER_ID     layer = LSET( aTrack->GetLayerSet() & copper ).Seq().front();
        std::shared_ptr<SHAPE> mine = aTrack->GetEffectiveShape( layer );
        DRC_CONSTRAINT         c = engine->EvalRules( EDGE_CLEARANCE_CONSTRAINT, aEdge, aTrack, UNDEFINED_LAYER );
        const int              need = c.GetValue().Min();
        int                    nearest = INT_MAX;
        VECTOR2I               at;

        if( !mine || c.GetSeverity() == RPT_SEVERITY_IGNORE || need < 0 )
            return;

        // the outline's lines from their middle (width 0), as full DRC does
        for( SHAPE* line : aEdge->MakeEffectiveShapes( true ) )
        {
            int      actual = 0;
            VECTOR2I pos;

            switch( line->Type() )
            {
            case SH_SEGMENT:    static_cast<SHAPE_SEGMENT*>( line )->SetWidth( 0 );    break;
            case SH_ARC:        static_cast<SHAPE_ARC*>( line )->SetWidth( 0 );        break;
            case SH_LINE_CHAIN: static_cast<SHAPE_LINE_CHAIN*>( line )->SetWidth( 0 ); break;
            default:                                                                   break;
            }

            if( mine->Collide( line, sub( need ), &actual, &pos ) && actual < nearest )
            {
                nearest = actual;
                at = pos;
            }

            delete line;
        }

        if( nearest != INT_MAX )
            aSink( DT_EDGE_CLEARANCE, -1, aEdge, "", layer, need, nearest, at );
    }

    /// What concerns the item alone: its sizes, keepouts, the outline
    void alone( PCB_TRACK* aTrack, const SINK& aSink )
    {
        const VECTOR2I     at = aTrack->Type() == PCB_VIA_T ? aTrack->GetPosition()
                                                            : ( aTrack->GetStart() + aTrack->GetEnd() ) / 2;
        const PCB_LAYER_ID layer = LSET( aTrack->GetLayerSet() & copper ).Seq().front();

        auto limit = [&]( DRC_CONSTRAINT_T aType, DrcType aKind, const char* aWhat, int aActual, int aFloor )
        {
            DRC_CONSTRAINT c = engine->EvalRules( aType, aTrack, nullptr, layer );

            if( c.GetSeverity() == RPT_SEVERITY_IGNORE )
                return;

            const int least = std::max( aFloor, c.GetValue().HasMin() ? c.GetValue().Min() : 0 );

            if( aActual < least )
                aSink( aKind, -1, nullptr, aWhat, layer, least, aActual, at );
            else if( c.GetValue().HasMax() && aActual > c.GetValue().Max() )
                aSink( aKind, -1, nullptr, std::string( aWhat ) + " (at most)", layer, c.GetValue().Max(), aActual, at );
        };

        if( aTrack->Type() == PCB_VIA_T )
        {
            PCB_VIA*  via = static_cast<PCB_VIA*>( aTrack );
            const int dia = via->GetWidth( layer ), drill = via->GetDrillValue();
            limit( VIA_DIAMETER_CONSTRAINT, DT_VIA_SIZE, "diameter", dia, bds.m_ViasMinSize );
            limit( HOLE_SIZE_CONSTRAINT, DT_VIA_SIZE, "drill", drill, bds.m_MinThroughDrill );
            limit( ANNULAR_WIDTH_CONSTRAINT, DT_VIA_SIZE, "annular ring", ( dia - drill ) / 2, bds.m_ViasMinAnnularWidth );
        }
        else
        {
            limit( TRACK_WIDTH_CONSTRAINT, DT_TRACK_WIDTH, "width", aTrack->GetWidth(), bds.m_TrackMinWidth );
        }

        std::shared_ptr<SHAPE> shape = aTrack->GetEffectiveShape( layer );

        for( const KEEPOUT& k : keepouts )
        {
            if( aTrack->Type() == PCB_VIA_T ? !k.zone->GetDoNotAllowVias() : !k.zone->GetDoNotAllowTracks() )
                continue;

            const LSEQ both = LSET( k.zone->GetLayerSet() & aTrack->GetLayerSet() & copper ).Seq();

            if( both.empty() || !k.area.Collide( shape.get(), 0 ) )
                continue;

            const wxString name = k.zone->GetZoneName();
            aSink( DT_KEEPOUT, -1, nullptr, "keepout" + ( name.IsEmpty() ? std::string() : " " + str( name ) ), both.front(), 0,
                   0, at );
        }

        if( hasOutline && !board->BoardOutline()->GetOutline().Collide( shape.get() ) )
            aSink( DT_COPPER_OUTSIDE_BOARD, -1, nullptr, "outside the board outline", layer, 0, 0, at );
    }
};


NEW_TRACK_CHECK::NEW_TRACK_CHECK( BOARD* aBoard, const std::vector<PCB_TRACK*>& aNew,
                                  const std::unordered_set<const BOARD_ITEM*>& aGone ) :
        m( std::make_unique<IMPL>( aBoard, aNew, aGone ) )
{
}


NEW_TRACK_CHECK::~NEW_TRACK_CHECK() = default;


std::vector<NEW_TRACK_CHECK::VIOLATION> NEW_TRACK_CHECK::Run()
{
    std::vector<VIOLATION> out;

    if( !m->engine )
        return out;

    for( size_t i = 0; i < m->fresh.size(); ++i )
    {
        PCB_TRACK* track = m->fresh[i];

        IMPL::SINK sink = [&]( DrcType aType, int aB, const BOARD_ITEM* aOther, const std::string& aWhat, PCB_LAYER_ID aLayer,
                               int aRequired, int aActual, const VECTOR2I& aPos )
        {
            VIOLATION v;
            v.a = (int) i;
            v.b = aB;
            v.drc.set_type( aType );
            v.drc.set_net_a( str( track->GetNetname() ) );
            v.drc.set_b( aOther ? describe( aOther ) : aWhat );

            if( aOther )
                v.drc.set_b_id( str( aOther->m_Uuid.AsString() ) );

            if( aOther && aOther->IsConnected() )
                v.drc.set_net_b( str( static_cast<const BOARD_CONNECTED_ITEM*>( aOther )->GetNetname() ) );

            if( aLayer != UNDEFINED_LAYER )
                v.drc.set_layer( str( LSET::Name( aLayer ) ) );

            v.drc.set_required( aRequired );
            v.drc.set_actual( aActual );
            v.drc.mutable_pos()->set_x( aPos.x );
            v.drc.mutable_pos()->set_y( aPos.y );
            out.push_back( std::move( v ) );
        };

        m->alone( track, sink );
        m->visit( track->GetBoundingBox(),
                  [&]( const IMPL::ENTRY& e )
                  {
                      // each pair of new ones once
                      if( e.index < 0 || e.index > (int) i )
                          m->pair( track, e, sink );

                      return true;
                  } );
    }

    auto rank = []( const VIOLATION& v )
    {
        return v.drc.type() == DT_SHORT ? 0 : v.drc.type() == DT_COPPER_OUTSIDE_BOARD || v.drc.type() == DT_KEEPOUT ? 1 : 2;
    };

    std::stable_sort( out.begin(), out.end(),
                      [&]( const VIOLATION& a, const VIOLATION& b )
                      {
                          if( rank( a ) != rank( b ) )
                              return rank( a ) < rank( b );

                          return std::llabs( a.drc.required() - a.drc.actual() ) > std::llabs( b.drc.required() - b.drc.actual() );
                      } );
    return out;
}


std::optional<VECTOR2I> NEW_TRACK_CHECK::FreeSpot( int aIndex, int aRadius )
{
    if( !m->engine || aIndex < 0 || aIndex >= (int) m->fresh.size() || m->fresh[aIndex]->Type() != PCB_VIA_T )
        return std::nullopt;

    std::unique_ptr<PCB_VIA> via( static_cast<PCB_VIA*>( m->fresh[aIndex]->Duplicate( IGNORE_PARENT_GROUP ) ) );
    const VECTOR2I           from = via->GetPosition();
    const int                radius = via->GetWidth( F_Cu ) / 2;
    constexpr double         STEP = 100000;
    int                      budget = 3000;
    std::vector<std::pair<double, VECTOR2I>> spots;

    for( double y = -aRadius; y <= aRadius; y += STEP )
    {
        for( double x = -aRadius; x <= aRadius; x += STEP )
        {
            if( const double d = std::hypot( x, y ); d > 0 && d <= aRadius )
                spots.emplace_back( d, from + VECTOR2I( KiROUND( x ), KiROUND( y ) ) );
        }
    }

    std::stable_sort( spots.begin(), spots.end(), []( const auto& a, const auto& b ) { return a.first < b.first; } );

    for( const auto& [d, pos] : spots )
    {
        if( budget-- <= 0 )
            break;

        via->SetPosition( pos );
        bool       bad = false;
        IMPL::SINK sink = [&]( DrcType, int, const BOARD_ITEM*, const std::string&, PCB_LAYER_ID, int, int, const VECTOR2I& )
        { bad = true; };

        m->visit( via->GetBoundingBox(),
                  [&]( const IMPL::ENTRY& e )
                  {
                      if( e.index == aIndex )
                          return true;

                      // no via in a pad, its own net's either
                      if( e.item->Type() == PCB_PAD_T && e.item->HitTest( pos, radius ) )
                          bad = true;
                      else
                          m->pair( via.get(), e, sink );

                      return !bad;
                  } );

        if( bad )
            continue;

        // (its sizes are wrong anywhere: only the place counts here)
        IMPL::SINK place = [&]( DrcType aType, int, const BOARD_ITEM*, const std::string&, PCB_LAYER_ID, int, int, const VECTOR2I& )
        { bad = bad || aType != DT_VIA_SIZE; };

        m->alone( via.get(), place );

        if( !bad )
            return pos;
    }

    return std::nullopt;
}

} // namespace kicadd
