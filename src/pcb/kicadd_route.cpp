/*
 * KiCadD: tracks drawn by KiCad's router without a canvas (see kicadd_route.h).
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include "pcb/kicadd_route.h"

#include <algorithm>
#include <cmath>
#include <set>

#include <board.h>
#include <board_design_settings.h>
#include <drc/drc_engine.h>
#include <footprint.h>
#include <pad.h>
#include <pcb_shape.h>
#include <pcb_track.h>
#include <zone.h>
#include <geometry/shape_arc.h>
#include <geometry/shape_segment.h>

#include <router/pns_arc.h>
#include <router/pns_debug_decorator.h>
#include <router/pns_kicad_iface.h>
#include <router/pns_line.h>
#include <router/pns_node.h>
#include <router/pns_placement_algo.h>
#include <router/pns_router.h>
#include <router/pns_routing_settings.h>
#include <router/pns_segment.h>
#include <router/pns_sizes_settings.h>
#include <router/pns_solid.h>
#include <router/pns_via.h>

namespace kicadd::route
{

namespace
{

constexpr int GAP_RANGE = 5000000;   // nm: nearer copper / edge than this is measured

std::string str( const wxString& aText )
{
    return aText.ToStdString( wxConvUTF8 );
}


std::string netOf( const BOARD_CONNECTED_ITEM* aItem )
{
    return aItem->GetNetCode() > 0 ? str( aItem->GetNetname() ) : std::string( "no net" );
}


std::string mm( long long aNm )
{
    char buf[32];
    std::snprintf( buf, sizeof( buf ), "%.4g", aNm / 1e6 );
    return buf;
}


/// "100.85,96": a position to 1 um (mm() keeps 4 digits, for lengths)
std::string pos( const VECTOR2I& aPos )
{
    auto one = []( int aNm )
    {
        char buf[32];
        std::snprintf( buf, sizeof( buf ), "%.3f", aNm / 1e6 );
        std::string t = buf;
        t.erase( t.find_last_not_of( '0' ) + 1 );

        if( t.back() == '.' )
            t.pop_back();

        return t == "-0" ? std::string( "0" ) : t;
    };

    return one( aPos.x ) + "," + one( aPos.y );
}


/// The router's view of the board, handing new copper to us instead of to a commit.
class IFACE : public PNS_KICAD_IFACE_BASE
{
public:
    void AddItem( PNS::ITEM* aItem ) override
    {
        PCB_TRACK* t = create( aItem );

        if( !t )
            return;

        aItem->SetParent( t );
        current.push_back( t );
        added.emplace_back( t );
    }

    void RemoveItem( PNS::ITEM* aItem ) override
    {
        BOARD_ITEM* parent = aItem->Parent();

        if( !parent )
            return;

        auto mine = std::find_if( added.begin(), added.end(),
                                  [&]( const std::unique_ptr<PCB_TRACK>& t ) { return t.get() == parent; } );

        if( mine != added.end() )
        {
            std::erase( current, mine->get() );
            added.erase( mine );
            return;
        }

        if( parent->Type() == PCB_TRACE_T || parent->Type() == PCB_ARC_T || parent->Type() == PCB_VIA_T )
            replaced.push_back( static_cast<PCB_TRACK*>( parent ) );
    }

    void UpdateItem( PNS::ITEM* aItem ) override {}

    int GetNetCode( PNS::NET_HANDLE aNet ) const override
    {
        return aNet ? static_cast<NETINFO_ITEM*>( aNet )->GetNetCode() : -1;
    }

    wxString GetNetName( PNS::NET_HANDLE aNet ) const override
    {
        return aNet ? static_cast<NETINFO_ITEM*>( aNet )->GetNetname() : wxString();
    }

    std::vector<std::unique_ptr<PCB_TRACK>> added;     ///< every route of the session
    std::vector<PCB_TRACK*>                 current;   ///< the route being committed
    std::vector<PCB_TRACK*>                 replaced;  ///< board tracks the router took out

private:
    PCB_TRACK* create( PNS::ITEM* aItem )
    {
        NETINFO_ITEM* net = static_cast<NETINFO_ITEM*>( aItem->Net() );

        if( !net )
            net = NETINFO_LIST::OrphanedItem();

        switch( aItem->Kind() )
        {
        case PNS::ITEM::SEGMENT_T:
        {
            PNS::SEGMENT* seg = static_cast<PNS::SEGMENT*>( aItem );
            PCB_TRACK*    t = new PCB_TRACK( m_board );
            t->SetStart( seg->Seg().A );
            t->SetEnd( seg->Seg().B );
            t->SetWidth( seg->Width() );
            t->SetLayer( GetBoardLayerFromPNSLayer( seg->Layers().Start() ) );
            t->SetNet( net );
            return t;
        }

        case PNS::ITEM::ARC_T:
        {
            PNS::ARC* arc = static_cast<PNS::ARC*>( aItem );
            PCB_ARC*  a = new PCB_ARC( m_board, static_cast<const SHAPE_ARC*>( arc->Shape( -1 ) ) );
            a->SetWidth( arc->Width() );
            a->SetLayer( GetBoardLayerFromPNSLayer( arc->Layers().Start() ) );
            a->SetNet( net );
            return a;
        }

        case PNS::ITEM::VIA_T:
        {
            PNS::VIA* via = static_cast<PNS::VIA*>( aItem );
            PCB_VIA*  v = new PCB_VIA( m_board );
            v->SetPosition( via->Pos() );
            v->SetWidth( PADSTACK::TEMP_ALL_LAYERS, via->Diameter( 0 ) );
            v->SetDrill( via->Drill() );
            v->SetNet( net );
            v->SetViaType( via->ViaType() );   // before SetLayerPair
            v->Padstack().SetUnconnectedLayerMode( via->UnconnectedLayerMode() );
            v->SetIsFree( via->IsFree() );
            v->SetLayerPair( GetBoardLayerFromPNSLayer( via->Layers().Start() ),
                             GetBoardLayerFromPNSLayer( via->Layers().End() ) );
            return v;
        }

        default:
            return nullptr;
        }
    }
};


std::string handle( const BOARD_ITEM* aItem )
{
    if( !aItem )
        return "?";

    switch( aItem->Type() )
    {
    case PCB_PAD_T:
    {
        const PAD* pad = static_cast<const PAD*>( aItem );
        return str( pad->GetParentFootprint()->GetReference() ) + "." + str( pad->GetNumber() );
    }

    case PCB_TRACE_T:
    case PCB_ARC_T:
        return "track " + netOf( static_cast<const BOARD_CONNECTED_ITEM*>( aItem ) ) + " ("
               + str( LSET::Name( aItem->GetLayer() ) ) + ")";

    case PCB_VIA_T:
        return "via " + netOf( static_cast<const BOARD_CONNECTED_ITEM*>( aItem ) );

    case PCB_ZONE_T:
    {
        const ZONE* zone = static_cast<const ZONE*>( aItem );

        if( zone->GetIsRuleArea() )
            return "keepout" + ( zone->GetZoneName().IsEmpty() ? std::string() : " " + str( zone->GetZoneName() ) );

        return "zone " + netOf( zone );
    }

    case PCB_SHAPE_T:
        if( aItem->GetLayer() == Edge_Cuts )
            return "board edge";

        return "graphic on " + str( LSET::Name( aItem->GetLayer() ) );

    case PCB_FOOTPRINT_T:
        return str( static_cast<const FOOTPRINT*>( aItem )->GetReference() );

    default:
        if( const FOOTPRINT* fp = aItem->GetParentFootprint() )
            return str( fp->GetReference() ) + " " + str( aItem->GetTypeDesc() );

        return str( aItem->GetTypeDesc() );
    }
}

} // namespace


std::string Describe( const BOARD_CONNECTED_ITEM* aItem )
{
    if( aItem && aItem->Type() == PCB_PAD_T )
        return "pad " + handle( aItem ) + " [" + netOf( aItem ) + "]";

    return handle( aItem );
}


struct SESSION::IMPL
{
    BOARD*                                  board;
    IFACE                                   iface;
    std::unique_ptr<PNS::ROUTING_SETTINGS>  settings;
    std::unique_ptr<PNS::ROUTER>            router;

    explicit IMPL( BOARD* aBoard ) :
            board( aBoard )
    {
        iface.SetBoard( aBoard );
        iface.SetDebugDecorator( new PNS::DEBUG_DECORATOR() );   // the interface deletes it
        router = std::make_unique<PNS::ROUTER>();
        router->SetInterface( &iface );
        router->ClearWorld();
        router->SyncWorld();

        settings = std::make_unique<PNS::ROUTING_SETTINGS>( nullptr, "" );
        settings->SetMode( PNS::RM_Walkaround );
        settings->SetFixAllSegments( true );
        settings->SetAllowDRCViolations( false );
        settings->SetRemoveLoops( true );
        router->LoadSettings( settings.get() );
        router->SetMode( PNS::PNS_MODE_ROUTE_SINGLE );
    }

    ~IMPL()
    {
        router->StopRouting();
        router.reset();   // gives the router instance back to the editor's
    }

    /// The router's head after a Move: where it ends, and whether it ends in a via.
    std::pair<VECTOR2I, bool> head( const VECTOR2I& aStart )
    {
        PNS::ITEM_SET traces = router->Placer()->Traces();

        for( PNS::ITEM* item : traces.CItems() )
        {
            if( item->Kind() == PNS::ITEM::LINE_T )
            {
                PNS::LINE* l = static_cast<PNS::LINE*>( item );

                if( l->PointCount() )
                    return { l->CLine().CLastPoint(), l->EndsWithVia() };
            }
        }

        return { aStart, false };
    }

    /// What stops a straight track from aFrom towards aTo on aLayer.
    void blocker( const VECTOR2I& aFrom, const VECTOR2I& aTo, int aPnsLayer, int aWidth, PNS::NET_HANDLE aNet,
                  RESULT& aOut )
    {
        if( aFrom == aTo )
            return;

        PNS::LINE line;
        line.SetShape( SHAPE_LINE_CHAIN( { aFrom, aTo } ) );
        line.SetWidth( std::max( aWidth, 1 ) );
        line.SetLayer( aPnsLayer );
        line.SetNet( aNet );

        if( std::optional<PNS::OBSTACLE> obs = router->GetWorld()->NearestObstacle( &line ) )
        {
            if( obs->m_item && obs->m_item->Parent() )
            {
                BOARD_ITEM* p = obs->m_item->Parent();
                aOut.blockedBy = p->IsConnected() ? Describe( static_cast<BOARD_CONNECTED_ITEM*>( p ) ) : handle( p );
                aOut.blockerAt = p->GetPosition();
            }
            else if( obs->m_item && obs->m_item->Kind() == PNS::ITEM::SOLID_T )
            {
                aOut.blockedBy = "board edge or keepout";
            }

            aOut.blockedAt = obs->m_ipFirst;
        }
    }

    /// The head collides (FixRoute refused it): with what
    void collision( RESULT& aOut )
    {
        PNS::ITEM_SET traces = router->Placer()->Traces();

        for( PNS::ITEM* item : traces.CItems() )
        {
            if( item->Kind() != PNS::ITEM::LINE_T )
                continue;

            if( std::optional<PNS::OBSTACLE> obs = router->GetWorld()->CheckColliding( item ) )
            {
                BOARD_ITEM* p = obs->m_item ? obs->m_item->Parent() : nullptr;
                aOut.blockedBy = !p ? std::string( "board edge or keepout" )
                                    : p->IsConnected() ? Describe( static_cast<BOARD_CONNECTED_ITEM*>( p ) )
                                                       : handle( p );

                if( p )
                    aOut.blockerAt = p->GetPosition();

                if( obs->m_item )
                    aOut.blockedAt = obs->m_item->Anchor( 0 );
            }
        }
    }

    /// aHit: the items a violation was found with
    void measure( const std::vector<PCB_TRACK*>& aNew, RESULT& aOut, std::set<const BOARD_ITEM*>* aHit = nullptr );
};


SESSION::SESSION( BOARD* aBoard ) :
        m_impl( std::make_unique<IMPL>( aBoard ) )
{
}


SESSION::~SESSION() = default;


std::vector<std::unique_ptr<PCB_TRACK>> SESSION::TakeAdded()
{
    m_impl->iface.current.clear();
    return std::move( m_impl->iface.added );
}


std::vector<PCB_TRACK*> SESSION::Replaced() const
{
    return m_impl->iface.replaced;
}


namespace
{

std::unique_ptr<PCB_VIA> throughVia( BOARD* aBoard, const VECTOR2I& aPos, int aNetCode, int aDiameter, int aDrill )
{
    auto v = std::make_unique<PCB_VIA>( aBoard );
    v->SetPosition( aPos );
    v->SetWidth( PADSTACK::TEMP_ALL_LAYERS, aDiameter );
    v->SetDrill( aDrill );
    v->SetNetCode( aNetCode );
    v->SetViaType( VIATYPE::THROUGH );   // before SetLayerPair
    v->SetLayerPair( F_Cu, B_Cu );
    return v;
}

} // namespace


RESULT SESSION::PlaceVia( const VECTOR2I& aPos, int aNetCode, int aDiameter, int aDrill )
{
    IMPL&  m = *m_impl;
    RESULT out;

    std::unique_ptr<PCB_VIA> v = throughVia( m.board, aPos, aNetCode, aDiameter, aDrill );

    PCB_VIA* raw = v.get();
    out.net = str( raw->GetNetname() );
    m.iface.added.push_back( std::move( v ) );
    m.measure( { raw }, out );

    // a keepout (the board's or a part's own): no clearance to measure, so looked at here
    std::string keepout;
    const auto  look = [&]( const ZONE* aZone )
    {
        if( keepout.empty() && aZone->GetIsRuleArea() && aZone->GetDoNotAllowVias()
            && ( aZone->GetLayerSet() & raw->GetLayerSet() & LSET::AllCuMask() ).any()
            && aZone->GetBoardOutline().Collide( aPos, aDiameter / 2 ) )
            keepout = handle( aZone );
    };

    for( const ZONE* zone : m.board->Zones() )
        look( zone );

    for( const FOOTPRINT* fp : m.board->Footprints() )
    {
        for( const ZONE* zone : fp->Zones() )
            look( zone );
    }

    if( !out.drc.empty() || !keepout.empty() )
    {
        std::erase_if( m.iface.added, [&]( const std::unique_ptr<PCB_TRACK>& a ) { return a.get() == raw; } );
        out.error = !keepout.empty() ? "the via would be in a " + keepout
                                     : "the via would break " + std::to_string( out.drc.size() ) + " rule(s)";
        out.viaAt = aPos;
        out.viaDiameter = aDiameter;
        out.viaDrill = aDrill;
        return out;
    }

    out.ok = true;
    out.vias = 1;
    return out;
}


std::vector<board::DrcViolation> SESSION::ViaBlockers( const VECTOR2I& aPos, int aNetCode, int aDiameter, int aDrill )
{
    IMPL&  m = *m_impl;
    RESULT res;

    std::unique_ptr<PCB_VIA>  v = throughVia( m.board, aPos, aNetCode, aDiameter, aDrill );
    std::set<const BOARD_ITEM*> measured;
    m.measure( { v.get() }, res, &measured );

    // worst first: touching, then the most clearance missing
    std::stable_sort( res.drc.begin(), res.drc.end(),
                      []( const board::DrcViolation& a, const board::DrcViolation& b )
                      {
                          if( ( a.actual() == 0 ) != ( b.actual() == 0 ) )
                              return a.actual() == 0;

                          return a.required() - a.actual() > b.required() - b.actual();
                      } );

    // what the router alone sees: a keepout, a rule between other kinds of items
    PNS::VIA via( aPos,
                  PNS_LAYER_RANGE( m.iface.GetPNSLayerFromBoardLayer( F_Cu ), m.iface.GetPNSLayerFromBoardLayer( B_Cu ) ),
                  aDiameter, aDrill, v->GetNet(), VIATYPE::THROUGH );
    PNS::NODE::OBSTACLES hits;
    m.router->GetWorld()->QueryColliding( &via, hits );

    for( const PNS::OBSTACLE& hit : hits )
    {
        const BOARD_ITEM* p = hit.m_item ? hit.m_item->Parent() : nullptr;

        if( p && !measured.insert( p ).second )
            continue;

        if( !p && !res.drc.empty() )     // the edge or a hole: measured above
            continue;

        board::DrcViolation d;
        d.set_type( board::DT_UNSPECIFIED );
        d.set_b( !p ? std::string( "board edge or keepout" )
                    : p->IsConnected() ? Describe( static_cast<const BOARD_CONNECTED_ITEM*>( p ) ) : handle( p ) );
        d.mutable_pos()->set_x( aPos.x );
        d.mutable_pos()->set_y( aPos.y );
        res.drc.push_back( d );

        if( !p )
            break;
    }

    return res.drc;
}


bool SESSION::ViaFits( const VECTOR2I& aPos, BOARD_CONNECTED_ITEM* aNetItem )
{
    IMPL&      m = *m_impl;
    PNS::NODE* world = m.router->GetWorld();
    PNS::ITEM* item = aNetItem ? world->FindItemByParent( aNetItem ) : nullptr;

    if( !item )
        return false;

    PNS::SIZES_SETTINGS sizes;
    m.iface.ImportSizes( sizes, item, aNetItem->GetNet(), aPos );

    PNS::VIA via( aPos,
                  PNS_LAYER_RANGE( m.iface.GetPNSLayerFromBoardLayer( F_Cu ), m.iface.GetPNSLayerFromBoardLayer( B_Cu ) ),
                  sizes.ViaDiameter(), sizes.ViaDrill(), aNetItem->GetNet(), VIATYPE::THROUGH );

    return !world->CheckColliding( &via );
}


RESULT SESSION::Route( const REQUEST& aReq )
{
    IMPL&        m = *m_impl;
    RESULT       out;
    PNS::ROUTER& router = *m.router;
    BOARD*       board = m.board;

    if( !aReq.fromItem )
    {
        out.error = "no start item";
        return out;
    }

    NETINFO_ITEM* net = aReq.fromItem->GetNet();
    out.net = netOf( aReq.fromItem );

    if( aReq.toItem && aReq.toItem->GetNetCode() != aReq.fromItem->GetNetCode() )
    {
        out.error = "the ends are on different nets (" + out.net + ", " + netOf( aReq.toItem ) + ")";
        return out;
    }

    // The layer: the one asked for, else the start's (SMD pad, track), else the end's, else F.Cu
    auto singleLayer = []( const BOARD_CONNECTED_ITEM* aItem ) -> PCB_LAYER_ID
    {
        if( !aItem )
            return UNDEFINED_LAYER;

        LSET cu = LSET( aItem->GetLayerSet() & LSET::AllCuMask() );
        return cu.count() == 1 ? cu.Seq().front() : UNDEFINED_LAYER;
    };

    PCB_LAYER_ID layer = aReq.layer;

    if( layer == UNDEFINED_LAYER )
        layer = singleLayer( aReq.fromItem );

    if( layer == UNDEFINED_LAYER && aReq.stops.empty() )
        layer = singleLayer( aReq.toItem );

    if( layer == UNDEFINED_LAYER )
        layer = F_Cu;

    if( !aReq.fromItem->IsOnLayer( layer ) )
    {
        out.error = "the start (" + Describe( aReq.fromItem ) + ") is not on " + str( LSET::Name( layer ) );
        return out;
    }

    PCB_LAYER_ID      last = layer;
    std::vector<STOP> stops = aReq.stops;

    // A stop on the start, the end or the stop before: a zero-length piece, which the router
    // does not survive (a via there crashes in VIA::PushoutForce)
    {
        VECTOR2I before = aReq.from;

        for( const STOP& st : stops )
        {
            if( ( st.pos - before ).EuclideanNorm() < 10000 || ( st.pos - aReq.to ).EuclideanNorm() < 10000 )
            {
                out.error = "a waypoint / via at " + pos( st.pos )
                            + " is on the route's start, end or the waypoint before: leave it out or move it"
                            + std::string( st.viaTo != UNDEFINED_LAYER || st.otherSide ? " (a via on its own, with no track to it: stitch_vias {at: [x, y], net})" : "" );
                return out;
            }

            before = st.pos;
        }
    }

    for( STOP& s : stops )
    {
        if( s.otherSide )
        {
            // the end's layer if it has one, else the other outer layer
            PCB_LAYER_ID endLayer = singleLayer( aReq.toItem );
            s.viaTo = endLayer != UNDEFINED_LAYER && endLayer != last ? endLayer : last == F_Cu ? B_Cu : F_Cu;
        }

        if( s.viaTo != UNDEFINED_LAYER )
        {
            if( s.viaTo == last )
            {
                out.error = "a via at " + pos( s.pos ) + " to " + str( LSET::Name( last ) )
                            + ", the layer the route is already on";
                return out;
            }

            last = s.viaTo;
        }
    }

    if( aReq.toItem && !aReq.toItem->IsOnLayer( last ) )
    {
        out.error = "the end (" + Describe( aReq.toItem ) + ") is not on " + str( LSET::Name( last ) )
                    + ", where the route arrives: put a via on the way (waypoint [x, y, layer])";
        return out;
    }

    out.layer = str( LSET::Name( layer ) );

    // straight-line length through the stops
    VECTOR2I prev = aReq.from;

    for( const STOP& s : stops )
    {
        out.direct += ( s.pos - prev ).EuclideanNorm();
        prev = s.pos;
    }

    out.direct += ( aReq.to - prev ).EuclideanNorm();
    out.ends = ( aReq.to - aReq.from ).EuclideanNorm();

    PNS::NODE* world = router.GetWorld();
    PNS::ITEM* startItem = world->FindItemByParent( aReq.fromItem );
    PNS::ITEM* endItem = aReq.toItem ? world->FindItemByParent( aReq.toItem ) : nullptr;

    if( !startItem )
    {
        out.error = "the router does not know the start (" + Describe( aReq.fromItem ) + ")";
        return out;
    }

    const int pnsLayer = m.iface.GetPNSLayerFromBoardLayer( layer );
    m.iface.SetStartLayerFromPCBNew( layer );

    PNS::SIZES_SETTINGS sizes;
    m.iface.ImportSizes( sizes, startItem, net, aReq.from );

    if( aReq.width > 0 )
    {
        sizes.SetTrackWidth( aReq.width );
        sizes.SetTrackWidthIsExplicit( true );
    }

    sizes.SetViaType( VIATYPE::THROUGH );
    router.UpdateSizes( sizes );
    out.width = sizes.TrackWidth();
    out.widthFrom = aReq.width > 0 ? std::string( "asked" ) : sizes.GetWidthSource().ToStdString( wxConvUTF8 );

    // the via that did not fit; the caller asks what is in its way (ViaBlockers)
    auto noVia = [&]( const VECTOR2I& aPos )
    {
        out.viaAt = aPos;
        out.viaDiameter = sizes.ViaDiameter();
        out.viaDrill = sizes.ViaDrill();
        return "no room for a via at " + pos( aPos );
    };

    auto fail = [&]( const VECTOR2I& aReached, const VECTOR2I& aTarget, int aLayer, const std::string& aWhy )
    {
        if( aReached == aTarget )
            m.collision( out );

        router.StopRouting();
        out.ok = false;
        out.error = aWhy;
        out.reached = aReached;

        if( out.blockedBy.empty() )
            m.blocker( aReached, aTarget, aLayer, out.width, net, out );

        // Stuck at a pad (between close pads, e.g. a solder jumper): the way out may be too
        // narrow for the width, from the pad's centre
        for( const auto& [item, pos] : { std::pair( aReq.fromItem, aReq.from ), std::pair( aReq.toItem, aReq.to ) } )
        {
            if( !out.viaAt && item && item->Type() == PCB_PAD_T && ( aReached - pos ).EuclideanNorm() < 1000000 )
            {
                out.error += "; the way out of " + handle( item ) + " is tight at width " + mm( out.width )
                             + ": try a narrower width, or start / end at a point inside the pad ([x, y]) "
                               "on the side the track leaves";
                break;
            }
        }

        return out;
    };

    auto viaBlocked = [&]( const VECTOR2I& aPos )
    {
        PNS::VIA via( aPos,
                      PNS_LAYER_RANGE( m.iface.GetPNSLayerFromBoardLayer( F_Cu ), m.iface.GetPNSLayerFromBoardLayer( B_Cu ) ),
                      sizes.ViaDiameter(), sizes.ViaDrill(), net, VIATYPE::THROUGH );

        return world->CheckColliding( &via ).has_value();
    };

    // A stub ending in a via (fanout tries many spots): the via and the straight stub must fit
    // before the router is asked, which is far slower to say no.
    if( aReq.endViaTo != UNDEFINED_LAYER && stops.empty() )
    {
        if( viaBlocked( aReq.to ) )
        {
            out.error = noVia( aReq.to );
            return out;
        }

        PNS::SEGMENT stub( SEG( aReq.from, aReq.to ), net );
        stub.SetWidth( sizes.TrackWidth() );
        stub.SetLayer( pnsLayer );

        if( std::optional<PNS::OBSTACLE> obs = world->CheckColliding( &stub ) )
        {
            out.error = "the via fits at " + pos( aReq.to ) + ", a straight track to it does not (a point with a clear line from the "
                        "start, or a route in two steps)";

            if( BOARD_ITEM* p = obs->m_item ? obs->m_item->Parent() : nullptr )
            {
                out.blockedBy = p->IsConnected() ? Describe( static_cast<BOARD_CONNECTED_ITEM*>( p ) ) : handle( p );
                out.blockerAt = p->GetPosition();
            }
            else
            {
                out.blockedBy = "board edge or keepout";
            }

            return out;
        }
    }

    if( !router.StartRouting( aReq.from, startItem, pnsLayer ) )
    {
        router.StopRouting();
        out.error = "the router cannot start at " + Describe( aReq.fromItem ) + " on " + out.layer;
        return out;
    }

    int curLayer = pnsLayer;

    for( const STOP& s : stops )
    {
        router.Move( s.pos, nullptr );
        auto [end, via] = m.head( aReq.from );

        // (a track that cannot end there because the via asked for does not fit: said as that)
        if( end != s.pos )
            return fail( end, s.pos, curLayer,
                         s.viaTo != UNDEFINED_LAYER && viaBlocked( s.pos ) ? noVia( s.pos )
                                                                          : "blocked on the way to " + pos( s.pos ) );

        if( s.viaTo != UNDEFINED_LAYER )
        {
            const int target = m.iface.GetPNSLayerFromBoardLayer( s.viaTo );

            sizes.ClearLayerPairs();
            sizes.AddLayerPair( curLayer, target );
            router.UpdateSizes( sizes );

            if( !router.IsPlacingVia() )
                router.ToggleViaPlacement();

            router.Move( s.pos, nullptr );
            auto [vEnd, vOk] = m.head( aReq.from );

            if( vEnd != s.pos || !vOk )
                return fail( vEnd, s.pos, curLayer, noVia( s.pos ) );

            // FixRoute answers true only at the end: fixed means the route now starts here
            router.FixRoute( s.pos, nullptr, false, false );

            if( router.Placer()->CurrentStart() != s.pos )
            {
                noVia( s.pos );
                return fail( s.pos, s.pos, curLayer, "the via at " + pos( s.pos ) + " collides" );
            }

            if( !router.SwitchLayer( target ) )
                return fail( s.pos, s.pos, curLayer, "cannot continue on " + str( LSET::Name( s.viaTo ) ) );

            curLayer = target;
        }
        else
        {
            router.FixRoute( s.pos, nullptr, false, false );

            if( router.Placer()->CurrentStart() != s.pos )
                return fail( s.pos, s.pos, curLayer, "the route to " + pos( s.pos ) + " collides" );
        }

        // a neck ends (or starts) here: the width from here on
        if( s.widthAfter > 0 )
        {
            sizes.SetTrackWidth( s.widthAfter );
            sizes.SetTrackWidthIsExplicit( true );
            router.UpdateSizes( sizes );
            out.width = std::max( out.width, s.widthAfter );
        }
    }

    router.Move( aReq.to, endItem );
    auto [end, via] = m.head( aReq.from );
    VECTOR2I to = aReq.to;

    // To a point on a track's middle, along the track: the router stops where the net's copper
    // starts (the track's end). That is the track reached: the route ends there, the rest of
    // the way is on the track already
    if( end != to && aReq.toItem && aReq.toItem->Type() == PCB_TRACE_T && aReq.endViaTo == UNDEFINED_LAYER
        && aReq.toItem->HitTest( end, 0 ) )
    {
        out.along += (long long) std::llround( VECTOR2D( to - end ).EuclideanNorm() );
        to = end;
    }

    if( end != to && aReq.endViaTo != UNDEFINED_LAYER && viaBlocked( aReq.to ) )
        return fail( end, aReq.to, curLayer, noVia( aReq.to ) );

    if( end != to )
        return fail( end, aReq.to, curLayer,
                     "blocked on the way to " + ( aReq.toItem ? Describe( aReq.toItem ) : pos( aReq.to ) ) );

    if( aReq.endViaTo != UNDEFINED_LAYER )
    {
        sizes.ClearLayerPairs();
        sizes.AddLayerPair( curLayer, m.iface.GetPNSLayerFromBoardLayer( aReq.endViaTo ) );
        router.UpdateSizes( sizes );

        if( !router.IsPlacingVia() )
            router.ToggleViaPlacement();

        router.Move( aReq.to, nullptr );
        auto [vEnd, vOk] = m.head( aReq.from );

        if( vEnd != aReq.to || !vOk )
            return fail( vEnd, aReq.to, curLayer, noVia( aReq.to ) );
    }

    m.iface.current.clear();

    if( !router.FixRoute( to, endItem, true, false ) )
        return fail( end, aReq.to, curLayer, "the last segment collides" );

    router.CommitRouting();

    std::vector<PCB_TRACK*> mine = m.iface.current;
    m.iface.current.clear();

    // a zero-length piece (a waypoint on a pad's anchor, a stop the router passed through) is
    // no track: out of the session, not drawn
    std::erase_if( mine, [&]( PCB_TRACK* t )
                   {
                       if( t->Type() != PCB_TRACE_T || t->GetStart() != t->GetEnd() )
                           return false;

                       if( PNS::ITEM* item = router.GetWorld()->FindItemByParent( t ) )
                           router.GetWorld()->Remove( item );

                       std::erase_if( m.iface.added, [&]( const std::unique_ptr<PCB_TRACK>& a ) { return a.get() == t; } );
                       return true;
                   } );

    // Near-zero pieces (< 10 um: the router's rounding next to a waypoint or a pad, e.g.
    // 107.4999,105.0001 -> 107.5,105): out, and the track next to them moved onto the point
    // kept. The request's own points (ends, waypoints) are the ones kept.
    {
        constexpr int         TINY = 10000;
        std::vector<VECTOR2I> keep = { aReq.from, aReq.to, to };

        for( const STOP& st : stops )
            keep.push_back( st.pos );

        auto kept = [&]( const VECTOR2I& p ) { return std::find( keep.begin(), keep.end(), p ) != keep.end(); };

        auto touching = [&]( const VECTOR2I& p, const PCB_TRACK* aSkip )
        {
            std::vector<PCB_TRACK*> at;

            for( PCB_TRACK* o : mine )
            {
                if( o == aSkip )
                    continue;

                if( o->Type() == PCB_VIA_T ? o->GetPosition() == p : ( o->GetStart() == p || o->GetEnd() == p ) )
                    at.push_back( o );
            }

            return at;
        };

        for( bool again = true; again; )
        {
            again = false;

            for( PCB_TRACK* t : mine )
            {
                if( t->Type() != PCB_TRACE_T || t->GetLength() >= TINY )
                    continue;

                // the point to give up: not one of the request's, joined to one other segment only
                VECTOR2I drop = t->GetEnd(), stay = t->GetStart();

                if( kept( drop ) && !kept( stay ) )
                    std::swap( drop, stay );

                std::vector<PCB_TRACK*> other = touching( drop, t );

                if( kept( drop ) || other.size() != 1 || other[0]->Type() != PCB_TRACE_T
                    || other[0]->GetLayer() != t->GetLayer() )
                {
                    std::swap( drop, stay );
                    other = touching( drop, t );

                    if( kept( drop ) || other.size() != 1 || other[0]->Type() != PCB_TRACE_T
                        || other[0]->GetLayer() != t->GetLayer() )
                        continue;
                }

                if( other[0]->GetStart() == drop )
                    other[0]->SetStart( stay );
                else
                    other[0]->SetEnd( stay );

                if( PNS::ITEM* item = router.GetWorld()->FindItemByParent( t ) )
                    router.GetWorld()->Remove( item );

                std::erase( mine, t );
                std::erase_if( m.iface.added, [&]( const std::unique_ptr<PCB_TRACK>& a ) { return a.get() == t; } );
                again = true;
                break;
            }
        }
    }

    // The new pieces on the way from the start to the end. Started on a track's middle, the router
    // also lays the track again in two halves either side of the point (branches off the way):
    // those are dropped below too, but they are no part of the route's way along the track.
    std::set<PCB_TRACK*> onPath;
    {
        auto at = [&]( const PCB_TRACK* x, const VECTOR2I& p )
        {
            return x->Type() == PCB_VIA_T ? x->GetPosition() == p : x->GetStart() == p || x->GetEnd() == p;
        };
        auto ends = [&]( const VECTOR2I& aPos, const BOARD_CONNECTED_ITEM* aItem, PCB_TRACK* x )
        {
            return at( x, aPos )
                   || ( aItem && aItem->Type() == PCB_PAD_T
                        && ( x->Type() == PCB_VIA_T ? aItem->HitTest( x->GetPosition(), 0 )
                                                    : aItem->HitTest( x->GetStart(), 0 ) || aItem->HitTest( x->GetEnd(), 0 ) ) );
        };

        // breadth first over the pieces joined end to end (a via joins whatever ends at it)
        std::map<PCB_TRACK*, PCB_TRACK*> prev;
        std::vector<PCB_TRACK*>          queue;

        for( PCB_TRACK* x : mine )
        {
            if( ends( aReq.from, aReq.fromItem, x ) )
            {
                prev[x] = nullptr;
                queue.push_back( x );
            }
        }

        PCB_TRACK* last = nullptr;

        for( size_t q = 0; q < queue.size() && !last; ++q )
        {
            PCB_TRACK* x = queue[q];

            if( ends( to, aReq.toItem, x ) )
            {
                last = x;
                break;
            }

            std::vector<VECTOR2I> pts = x->Type() == PCB_VIA_T ? std::vector<VECTOR2I>{ x->GetPosition() }
                                                               : std::vector<VECTOR2I>{ x->GetStart(), x->GetEnd() };

            for( PCB_TRACK* y : mine )
            {
                if( prev.count( y ) )
                    continue;

                if( std::any_of( pts.begin(), pts.end(), [&]( const VECTOR2I& p ) { return at( y, p ); } ) )
                {
                    prev[y] = x;
                    queue.push_back( y );
                }
            }
        }

        for( PCB_TRACK* x = last; x; x = prev[x] )
            onPath.insert( x );

        if( !last )   // no way found through them (not expected): every piece counts, as before
            onPath.insert( mine.begin(), mine.end() );
    }

    // A route that starts or ends on a track's middle: the router can lay a new segment over the
    // existing one (from its end to the point) and leave the old one too. Copper over copper of
    // the net on the layer adds nothing: out, and said as "along the existing track"
    {
        // the board's track of the net on the layer under all of t (one the router took out counts:
        // it was there before), or nothing
        auto coveredBy = [&]( const PCB_TRACK* t ) -> PCB_TRACK*
        {
            if( t->Type() != PCB_TRACE_T )
                return nullptr;

            const SEG s( t->GetStart(), t->GetEnd() );

            for( PCB_TRACK* o : m.board->Tracks() )
            {
                if( o->Type() != PCB_TRACE_T || o->GetNetCode() != t->GetNetCode() || o->GetLayer() != t->GetLayer() )
                    continue;

                const SEG os( o->GetStart(), o->GetEnd() );

                // both ends on the old one's axis (within 1 um), as wide or narrower
                if( os.Distance( s.A ) <= 1000 && os.Distance( s.B ) <= 1000 && t->GetWidth() <= o->GetWidth() )
                    return o;
            }

            return nullptr;
        };

        std::set<PCB_TRACK*> keepOld;   // taken out by the router, but its copper is what it laid again

        std::erase_if( mine, [&]( PCB_TRACK* t )
                       {
                           PCB_TRACK* old = coveredBy( t );

                           if( !old )
                               return false;

                           if( onPath.count( t ) )
                               out.along += t->GetLength();

                           keepOld.insert( old );

                           if( PNS::ITEM* item = router.GetWorld()->FindItemByParent( t ) )
                               router.GetWorld()->Remove( item );

                           std::erase_if( m.iface.added, [&]( const std::unique_ptr<PCB_TRACK>& a ) { return a.get() == t; } );
                           return true;
                       } );

        // Partly over one (the route starting on a track's middle and running on past its end):
        // the new segment's end on the old track moved to the old track's end, so the two meet
        // end to end. Only an end no other new segment is joined to (the route's own end).
        for( PCB_TRACK* t : mine )
        {
            if( t->Type() != PCB_TRACE_T )
                continue;

            for( PCB_TRACK* o : m.board->Tracks() )
            {
                if( o->Type() != PCB_TRACE_T || o == t || o->GetNetCode() != t->GetNetCode()
                    || o->GetLayer() != t->GetLayer() || t->GetWidth() > o->GetWidth() )
                    continue;

                const SEG       s( t->GetStart(), t->GetEnd() );
                const SEG       os( o->GetStart(), o->GetEnd() );
                const VECTOR2D  d( s.B - s.A );
                const double    len = d.EuclideanNorm();

                if( len < 1 || s.LineDistance( os.A ) > 1000 || s.LineDistance( os.B ) > 1000 )
                    continue;

                // the old one's ends along the new one (0 its start, len its end)
                const double pa = VECTOR2D( os.A - s.A ).Dot( d ) / len;
                const double pb = VECTOR2D( os.B - s.A ).Dot( d ) / len;
                const double lo = std::min( pa, pb ), hi = std::max( pa, pb );
                const VECTOR2I loEnd = pa < pb ? os.A : os.B, hiEnd = pa < pb ? os.B : os.A;

                auto alone = [&]( const VECTOR2I& p )
                {
                    return std::none_of( mine.begin(), mine.end(), [&]( PCB_TRACK* x )
                                         {
                                             return x != t && ( x->Type() == PCB_VIA_T ? x->GetPosition() == p
                                                                                       : x->GetStart() == p || x->GetEnd() == p );
                                         } );
                };

                // over its start only (the old end inside the new segment)
                if( lo <= 1000 && hi > 1000 && hi < len - 1000 && alone( s.A ) )
                {
                    out.along += (long long) std::llround( hi );
                    t->SetStart( hiEnd );
                    keepOld.insert( o );
                }
                // over its end only
                else if( hi >= len - 1000 && lo < len - 1000 && lo > 1000 && alone( s.B ) )
                {
                    out.along += (long long) std::llround( len - lo );
                    t->SetEnd( loEnd );
                    keepOld.insert( o );
                }
            }
        }

        std::erase_if( m.iface.replaced, [&]( PCB_TRACK* o ) { return keepOld.count( o ) > 0; } );
    }

    // How far the track goes outside the box between two consecutive points of its path (an
    // obstacle gone round between waypoints): said, and refused when strict. Inside the end
    // items (a pad's breakout) does not count.
    {
        std::vector<VECTOR2I> path = { aReq.from };

        for( const STOP& st : stops )
            path.push_back( st.pos );

        path.push_back( aReq.to );

        auto outside = [&]( const VECTOR2I& p )
        {
            double best = -1;

            for( size_t i = 0; i + 1 < path.size(); ++i )
            {
                BOX2I box( path[i], VECTOR2I( 0, 0 ) );
                box.Merge( path[i + 1] );
                double dx = std::max( { (double) box.GetLeft() - p.x, 0.0, (double) p.x - box.GetRight() } );
                double dy = std::max( { (double) box.GetTop() - p.y, 0.0, (double) p.y - box.GetBottom() } );
                double d = std::hypot( dx, dy );

                if( best < 0 || d < best )
                    best = d;
            }

            return best;
        };

        for( PCB_TRACK* t : mine )
        {
            for( const VECTOR2I& p : { t->GetStart(), t->GetEnd() } )
            {
                if( ( aReq.fromItem && aReq.fromItem->HitTest( p, 0 ) ) || ( aReq.toItem && aReq.toItem->HitTest( p, 0 ) ) )
                    continue;

                if( double d = outside( p ); d > out.stray )
                {
                    out.stray = (long long) d;
                    out.strayAt = p;
                }
            }
        }

        if( out.stray < 50000 )   // 0.05 mm: rounding and 45-degree corners, not a detour
        {
            out.stray = 0;
            out.strayAt.reset();
        }
    }

    for( PCB_TRACK* t : mine )
    {
        if( t->Type() == PCB_VIA_T )
        {
            out.vias++;
        }
        else
        {
            out.segments++;
            out.length += t->GetLength();
        }
    }

    m.measure( mine, out );

    // A rule the router does not keep (hole to hole, copper on a cut-out), or a strict route
    // that strays: take the route out of the session again, so it is neither drawn nor in the
    // way of the next ones
    const bool  strayed = aReq.strict && out.stray > 0;
    std::string refused;

    for( size_t i = 0; i < mine.size() && refused.empty() && aReq.refuse; ++i )
        refused = aReq.refuse( mine[i] );

    if( !out.drc.empty() || strayed || !refused.empty() )
    {
        for( PCB_TRACK* t : mine )
        {
            if( PNS::ITEM* item = router.GetWorld()->FindItemByParent( t ) )
                router.GetWorld()->Remove( item );

            std::erase_if( m.iface.added, [&]( const std::unique_ptr<PCB_TRACK>& a ) { return a.get() == t; } );
        }

        out.ok = false;

        if( !out.drc.empty() )
            out.error = "the route would break " + std::to_string( out.drc.size() ) + " rule(s) the router does not keep "
                        "(e.g. hole to hole); not kept";
        else if( !refused.empty() )
            out.error = refused;
        else
            out.error = "strict: the route leaves the way through the waypoints by " + mm( out.stray ) + " mm at "
                        + mm( out.strayAt->x ) + "," + mm( out.strayAt->y )
                        + " (round something in the way); not kept: a waypoint there, or clear the way";

        return out;
    }

    // the layers in the order the route takes them: "B.Cu -> F.Cu"
    for( const STOP& s : stops )
    {
        if( s.viaTo != UNDEFINED_LAYER )
            out.layer += " -> " + str( LSET::Name( s.viaTo ) );
    }

    if( aReq.endViaTo != UNDEFINED_LAYER )
        out.layer += " -> " + str( LSET::Name( aReq.endViaTo ) );

    out.ok = true;
    return out;
}


void SESSION::IMPL::measure( const std::vector<PCB_TRACK*>& aNew, RESULT& aOut, std::set<const BOARD_ITEM*>* aHit )
{
    std::shared_ptr<DRC_ENGINE> engine = board->GetDesignSettings().m_DRCEngine;
    std::set<const BOARD_ITEM*> gone( iface.replaced.begin(), iface.replaced.end() );
    std::set<const BOARD_ITEM*> mine( aNew.begin(), aNew.end() );
    const LSET                  copper = LSET::AllCuMask();
    const int                   epsilon = board->GetDesignSettings().GetDRCEpsilon();

    std::set<std::pair<const BOARD_ITEM*, const BOARD_ITEM*>> reported;

    auto test = [&]( PCB_TRACK* aTrack, BOARD_ITEM* aOther, bool aEdge )
    {
        LSET layers = aEdge ? ( aTrack->GetLayerSet() & copper ) : ( aTrack->GetLayerSet() & aOther->GetLayerSet() & copper );

        for( PCB_LAYER_ID layer : layers.Seq() )
        {
            std::shared_ptr<SHAPE> a = aTrack->GetEffectiveShape( layer );
            int      actual = 0;
            VECTOR2I pos;

            if( !a )
                continue;

            if( aEdge )
            {
                // the outline's lines, not a filled board shape's inside; from the line's middle
                // (width 0), as full DRC and the router measure the board edge
                bool hit = false;

                for( SHAPE* edge : static_cast<PCB_SHAPE*>( aOther )->MakeEffectiveShapes( true ) )
                {
                    int      d = 0;
                    VECTOR2I p;

                    if( aOther->GetLayer() == Edge_Cuts )
                    {
                        switch( edge->Type() )
                        {
                        case SH_SEGMENT:    static_cast<SHAPE_SEGMENT*>( edge )->SetWidth( 0 );    break;
                        case SH_ARC:        static_cast<SHAPE_ARC*>( edge )->SetWidth( 0 );        break;
                        case SH_LINE_CHAIN: static_cast<SHAPE_LINE_CHAIN*>( edge )->SetWidth( 0 ); break;
                        default:                                                                   break;
                        }
                    }

                    if( a->Collide( edge, GAP_RANGE, &d, &p ) && ( !hit || d < actual ) )
                    {
                        hit = true;
                        actual = d;
                        pos = p;
                    }

                    delete edge;
                }

                if( !hit )
                    continue;
            }
            else
            {
                std::shared_ptr<SHAPE> b = aOther->GetEffectiveShape( layer );

                if( !b || !a->Collide( b.get(), GAP_RANGE, &actual, &pos ) )
                    continue;

                // a via wholly on a rectangular pad: KiCad's distance there is the one to the
                // pad's edge from inside, so a dead short read as a gap (beta.25)
                if( actual > 0 && a->Collide( b.get(), 0 ) )
                    actual = 0;
            }

            if( aOut.minGap < 0 || actual < aOut.minGap )
            {
                aOut.minGap = actual;
                aOut.gapTo = aOther->IsConnected() ? Describe( static_cast<BOARD_CONNECTED_ITEM*>( aOther ) )
                                                   : handle( aOther );
            }

            if( !engine )
                continue;

            DRC_CONSTRAINT c = engine->EvalRules( aEdge ? EDGE_CLEARANCE_CONSTRAINT : CLEARANCE_CONSTRAINT, aTrack,
                                                  aOther, layer );
            int required = c.GetValue().Min();

            // the same epsilon as full DRC (lengths in nm round; the router keeps exactly the
            // clearance). Copper on the edge itself is wrong whatever the rule says.
            if( aEdge && actual == 0 )
                required = std::max( required, 1 );
            else if( c.GetSeverity() == RPT_SEVERITY_IGNORE || required <= 0 || actual >= required - epsilon )
                continue;

            if( !reported.insert( { aTrack, aOther } ).second )
                continue;

            if( aHit )
                aHit->insert( aOther );

            board::DrcViolation v;
            v.set_type( aEdge ? board::DT_EDGE_CLEARANCE : actual == 0 ? board::DT_SHORT : board::DT_CLEARANCE );
            v.set_a( "new " + handle( aTrack ) );
            v.set_b( aOther->IsConnected() ? Describe( static_cast<BOARD_CONNECTED_ITEM*>( aOther ) ) : handle( aOther ) );
            v.set_net_a( netOf( aTrack ) );

            if( aOther->IsConnected() )
                v.set_net_b( netOf( static_cast<BOARD_CONNECTED_ITEM*>( aOther ) ) );

            v.set_layer( str( LSET::Name( layer ) ) );
            v.set_required( required );
            v.set_actual( actual );
            v.mutable_pos()->set_x( pos.x );
            v.mutable_pos()->set_y( pos.y );
            aOut.drc.push_back( v );
        }
    };

    auto otherNet = [&]( const BOARD_CONNECTED_ITEM* aA, const BOARD_CONNECTED_ITEM* aB )
    {
        return aA->GetNetCode() <= 0 || aB->GetNetCode() <= 0 || aA->GetNetCode() != aB->GetNetCode();
    };

    for( PCB_TRACK* t : aNew )
    {
        BOX2I area = t->GetBoundingBox();
        area.Inflate( GAP_RANGE );

        for( FOOTPRINT* fp : board->Footprints() )
        {
            if( !area.Intersects( fp->GetBoundingBox( false ) ) )
                continue;

            for( PAD* pad : fp->Pads() )
            {
                if( otherNet( t, pad ) && area.Intersects( pad->GetBoundingBox() ) )
                    test( t, pad, false );
            }
        }

        for( PCB_TRACK* other : board->Tracks() )
        {
            if( !gone.count( other ) && otherNet( t, other ) && area.Intersects( other->GetBoundingBox() ) )
                test( t, other, false );
        }

        for( const std::unique_ptr<PCB_TRACK>& other : iface.added )   // earlier routes of the session
        {
            if( !mine.count( other.get() ) && otherNet( t, other.get() ) && area.Intersects( other->GetBoundingBox() ) )
                test( t, other.get(), false );
        }

        // a via's drill against every other hole, of any net (hole to hole); the router only
        // keeps copper clearances
        if( t->Type() == PCB_VIA_T )
        {
            std::shared_ptr<SHAPE_SEGMENT> hole = t->GetEffectiveHoleShape();

            auto testHole = [&]( BOARD_ITEM* aOther )
            {
                std::shared_ptr<SHAPE_SEGMENT> other = aOther->GetEffectiveHoleShape();
                int                            d = 0;
                VECTOR2I                       p;

                if( !hole || !other || !hole->Collide( other.get(), GAP_RANGE, &d, &p ) )
                    return;

                int required = engine ? engine->EvalRules( HOLE_TO_HOLE_CONSTRAINT, t, aOther, UNDEFINED_LAYER )
                                                .GetValue().Min()
                                      : 0;

                required = std::max( required, board->GetDesignSettings().m_HoleToHoleMin );

                if( d >= required - epsilon || !reported.insert( { t, aOther } ).second )
                    return;

                if( aHit )
                    aHit->insert( aOther );

                board::DrcViolation v;
                v.set_type( board::DT_HOLE_TO_HOLE );
                v.set_a( "new " + handle( t ) );
                v.set_b( aOther->IsConnected() ? Describe( static_cast<BOARD_CONNECTED_ITEM*>( aOther ) ) : handle( aOther ) );
                v.set_net_a( netOf( t ) );
                v.set_required( required );
                v.set_actual( d );
                v.mutable_pos()->set_x( p.x );
                v.mutable_pos()->set_y( p.y );
                aOut.drc.push_back( v );
            };

            for( FOOTPRINT* fp : board->Footprints() )
            {
                if( !area.Intersects( fp->GetBoundingBox( false ) ) )
                    continue;

                for( PAD* pad : fp->Pads() )
                {
                    if( pad->HasHole() && area.Intersects( pad->GetBoundingBox() ) )
                        testHole( pad );
                }
            }

            for( PCB_TRACK* other : board->Tracks() )
            {
                if( other->Type() == PCB_VIA_T && !gone.count( other ) && area.Intersects( other->GetBoundingBox() ) )
                    testHole( other );
            }

            for( const std::unique_ptr<PCB_TRACK>& other : iface.added )
            {
                if( other.get() != t && other->Type() == PCB_VIA_T && area.Intersects( other->GetBoundingBox() ) )
                    testHole( other.get() );
            }
        }

        for( BOARD_ITEM* item : board->Drawings() )
        {
            if( item->Type() == PCB_SHAPE_T && item->GetLayer() == Edge_Cuts && area.Intersects( item->GetBoundingBox() ) )
                test( t, item, true );
        }

        // cut-outs drawn in footprints (mounting holes, slots)
        for( FOOTPRINT* fp : board->Footprints() )
        {
            if( !area.Intersects( fp->GetBoundingBox( false ) ) )
                continue;

            for( BOARD_ITEM* item : fp->GraphicalItems() )
            {
                if( item->Type() == PCB_SHAPE_T && item->GetLayer() == Edge_Cuts && area.Intersects( item->GetBoundingBox() ) )
                    test( t, item, true );
            }
        }
    }
}

} // namespace kicadd::route
