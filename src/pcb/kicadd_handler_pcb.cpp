/*
 * KiCadD - compact, spatially scoped board API handler.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include "kicadd_handler_pcb.h"
#include "pcb/kicadd_findnet.h"
#include "common/kicadd_copilot.h"
#include "kicadd_local_drc.h"
#include "common/kicadd_diskstamp.h"
#include "kicadd_render.h"
#include "lcsc/kicadd_lcsc.h"

#include <algorithm>
#include <numeric>
#include <chrono>
#include <cstdio>
#include <climits>
#include <set>
#include <regex>
#include <unordered_map>
#include <unordered_set>

#include <api/pcb_context.h>
#include <eda_draw_frame.h>
#include <pcb_base_frame.h>
#include <pcb_base_edit_frame.h>
#include <class_draw_panel_gal.h>
#include <tool/tool_manager.h>
#include <board_design_settings.h>
#include <drc/drc_engine.h>
#include <frame_type.h>
#include <mail_type.h>
#include <lib_id.h>
#include <netlist_reader/pcb_netlist_utils.h>
#include <pcb_io/kicad_sexpr/pcb_io_kicad_sexpr.h>
#include <wx/filename.h>
#include <wx/tokenzr.h>
#include <board.h>
#include <eda_pattern_match.h>
#include <wx/log.h>
#include <wx/regex.h>
#include <board_commit.h>
#include <footprint.h>
#include <footprint_utils.h>
#include <tracks_cleaner.h>
#include <cleanup_item.h>
#include <view/view.h>
#include <pad.h>
#include <pcb_track.h>
#include <tuple>
#include <geometry/shape_circle.h>
#include <geometry/shape_arc.h>
#include <zone.h>
#include <geometry/seg.h>
#include <geometry/shape_poly_set.h>
#include <cmath>
#include <netinfo.h>
#include <connectivity/connectivity_data.h>
#include <connectivity/connectivity_algo.h>
#include <ratsnest/ratsnest_data.h>
#include <netlist_reader/board_netlist_updater.h>
#include "pcb/kicadd_lengths.h"
#include "pcb/kicadd_autoplace.h"
#include "pcb/kicadd_fab.h"
#include "pcb/kicadd_picture.h"
#include "pcb/kicadd_audit.h"
#include "pcb/kicadd_diff.h"
#include "pcb/kicadd_silk.h"
#include "common/kicadd_ipc2221.h"
#include "lcsc/kicadd_parts.h"
#include "pcb/kicadd_fpgen.h"
#include "common/kicadd_libtable.h"
#include <pcb_io/kicad_sexpr/pcb_io_kicad_sexpr.h>
#include <wx/ffile.h>
#include <project/net_settings.h>
#include <project_pcb.h>
#include <footprint_library_adapter.h>
#include <netclass.h>
#include <pcb_text.h>
#include <pcb_field.h>
#include <trigo.h>
#include <netlist_reader/pcb_netlist.h>
#include <kiface_ids.h>
#include <kiface_services.h>
#include <kiway.h>
#include <reporter.h>
#include "pcb/kicadd_new_tracks.h"
#include "pcb/kicadd_thermals.h"
#include "pcb/kicadd_route.h"
#include "pcb/kicadd_impedance.h"
#include "pcb/kicadd_pdn.h"
#include "pcb/kicadd_mouth.h"
#include <pcb_edit_frame.h>
#include <pcb_shape.h>
#include <convert_shape_list_to_polygon.h>
#include <pcb_group.h>
#include <pcb_generator.h>
#include <pcb_textbox.h>
#include <zone_settings.h>
#include <wx/ffile.h>

using namespace kicadd::board;

namespace
{

std::string shortId( const KIID& aId )
{
    return aId.AsStdString().substr( 0, 8 );
}


/// the biggest piece of a board outline (what zones create pours over)
bool biggestOutline( const SHAPE_POLY_SET& aSet, SHAPE_LINE_CHAIN& aOut )
{
    if( aSet.OutlineCount() == 0 )
        return false;

    int best = 0;

    for( int i = 1; i < aSet.OutlineCount(); ++i )
    {
        if( std::abs( aSet.COutline( i ).Area() ) > std::abs( aSet.COutline( best ).Area() ) )
            best = i;
    }

    aOut = aSet.COutline( best );
    aOut.SetClosed( true );
    return true;
}


/// two closed outlines that are the same within 0.01 mm along their length (arcs are
/// polygonised by each owner with its own error)
bool sameOutline( const SHAPE_LINE_CHAIN& aA, const SHAPE_LINE_CHAIN& aB )
{
    SHAPE_POLY_SET a, b, x;
    a.AddOutline( aA );
    b.AddOutline( aB );
    x.BooleanXor( a, b );
    return x.Area() <= 10000.0 * (double) std::max<long long>( aA.Length(), aB.Length() );
}


/// "; the outline is broken by lines in footprints: J5 (2 on Edge.Cuts) ..." or "" when none:
/// a footprint that draws on Edge.Cuts adds those lines to the board's outline.
std::string edgeCutsInFootprints( const BOARD& aBoard )
{
    std::string list;
    int         n = 0;

    for( FOOTPRINT* fp : aBoard.Footprints() )
    {
        int lines = 0;

        for( BOARD_ITEM* item : fp->GraphicalItems() )
            lines += item->GetLayer() == Edge_Cuts;

        if( lines && n++ < 8 )
            list += ( list.empty() ? "" : ", " ) + fp->GetReference().ToStdString( wxConvUTF8 ) + " ("
                    + std::to_string( lines ) + ")";
    }

    if( list.empty() )
        return "";

    return "; footprints that draw on Edge.Cuts join the outline: " + list
           + " (an edge connector marking where the board edge goes: replace the part with lcsc= again, "
             "which moves that line to Dwgs.User, or delete it in the footprint editor)";
}


constexpr int DEFAULT_RADIUS_LIMIT = 64;
constexpr int DEFAULT_NET_LIMIT    = 256;


ApiResponseStatus makeError( ApiStatusCode aCode, const std::string& aMsg )
{
    ApiResponseStatus e;
    e.set_status( aCode );
    e.set_error_message( aMsg );
    return e;
}


void setPoint( Point* aOut, const VECTOR2I& aPt )
{
    aOut->set_x( aPt.x );
    aOut->set_y( aPt.y );
}


std::string shortId( const BOARD_ITEM* aItem )
{
    return aItem->m_Uuid.AsStdString().substr( 0, 8 );
}


std::string netOf( const BOARD_ITEM* aItem )
{
    if( const BOARD_CONNECTED_ITEM* c = dynamic_cast<const BOARD_CONNECTED_ITEM*>( aItem ) )
    {
        if( c->GetNetCode() > 0 )
            return c->GetNetname().ToStdString();
    }

    return {};
}


std::string netName( BOARD* aBoard, int aCode )
{
    const NETINFO_ITEM* net = aBoard->FindNet( aCode );
    return net ? net->GetNetname().ToStdString() : std::to_string( aCode );
}


/// Fill the fields shared by every item kind; caller fills geometry.
CompactItem makeItem( ItemKind aKind, const BOARD_ITEM* aItem, std::string aHandle )
{
    CompactItem out;
    out.set_kind( aKind );
    out.set_handle( std::move( aHandle ) );
    out.set_net( netOf( aItem ) );
    setPoint( out.mutable_pos(), aItem->GetPosition() );
    return out;
}


/// The unrouted-connection count every tool reports, the same way: without rebuilding deferred
/// nets (they are named, not counted), and naming the large nets (more than aMinPads pads, the
/// ones moves defer) that are counted, with their share: "GND 24". A count that jumps when a
/// tool rebuilds GND then says why.
struct UNCONNECTED
{
    int                      count = 0;
    std::vector<std::string> pending;
    std::vector<std::string> large;
};


UNCONNECTED unconnectedNow( BOARD* aBoard, int aMinPads )
{
    UNCONNECTED                        u;
    std::shared_ptr<CONNECTIVITY_DATA> conn = aBoard->GetConnectivity();
    u.count = (int) conn->GetUnconnectedCountNoFlush( false );
    const std::vector<int> pending = conn->GetPendingRatsnestNets();

    for( int net : pending )
        u.pending.push_back( netName( aBoard, net ) );

    std::map<int, int> padsPerNet;

    for( const FOOTPRINT* fp : aBoard->Footprints() )
        for( const PAD* pad : fp->Pads() )
            if( pad->GetNetCode() > 0 )
                padsPerNet[pad->GetNetCode()]++;

    std::map<int, int> edges;

    conn->RunOnUnconnectedEdgesNoFlush(
            [&]( int aNet, const CN_EDGE& )
            {
                auto it = padsPerNet.find( aNet );

                if( it != padsPerNet.end() && it->second > aMinPads )
                    edges[aNet]++;

                return true;
            } );

    for( const auto& [net, n] : edges )
        u.large.push_back( netName( aBoard, net ) + " " + std::to_string( n ) );

    return u;
}


template <typename MSG>
void fillUnconnected( MSG& aOut, const UNCONNECTED& aU )
{
    aOut.set_unconnected( aU.count );
    aOut.clear_ratsnest_pending();
    aOut.clear_large_included();

    for( const std::string& n : aU.pending )
        aOut.add_ratsnest_pending( n );

    for( const std::string& n : aU.large )
        aOut.add_large_included( n );
}


/// query_area via_net: free through-via spots of a net round aCenter (defined with icBodies).
std::optional<std::string> viaSpots( BOARD* aBoard, const VECTOR2I& aCenter, int64_t aRadius,
                                     const std::string& aNet, int aLimit, QueryResponse& aOut );

/// A route that failed at a via: what is in its way, the free spots near it (defined there too).
void explainVia( BOARD* aBoard, kicadd::route::SESSION& aSession, BOARD_CONNECTED_ITEM* aNetItem,
                 kicadd::route::RESULT& aRes, const std::function<bool( const VECTOR2I& )>& aWanted = nullptr );


CompactItem describeFootprint( const FOOTPRINT* aFp )
{
    CompactItem out = makeItem( IK_FOOTPRINT, aFp, aFp->GetReference().ToStdString() );
    out.set_layer( LSET::Name( aFp->GetLayer() ).ToStdString() );
    out.set_rot_decideg( aFp->GetOrientation().AsTenthsOfADegree() );

    BOX2I body = aFp->GetBoundingBox( false );
    out.mutable_size()->set_x( body.GetWidth() );
    out.mutable_size()->set_y( body.GetHeight() );
    return out;
}


CompactItem describePad( const PAD* aPad )
{
    const FOOTPRINT* parent = aPad->GetParentFootprint();
    std::string      handle = parent ? parent->GetReference().ToStdString() : std::string( "?" );
    handle += "." + aPad->GetNumber().ToStdString();

    CompactItem out = makeItem( IK_PAD, aPad, std::move( handle ) );

    // Pads on a single copper layer report it; through-hole pads leave it empty.
    LSET cu = aPad->GetLayerSet() & LSET::AllCuMask();

    if( cu.count() == 1 )
        out.set_layer( LSET::Name( aPad->GetLayer() ).ToStdString() );

    // copper size as placed (rotation applied): a 90-degree pad reads as it lies on the board;
    // any other angle gives its bounding box
    PCB_LAYER_ID sizeLayer = cu.count() ? cu.Seq().front() : F_Cu;
    VECTOR2I     sz = aPad->GetSize( sizeLayer );

    // a custom shape (a USB-C's A4B9): its anchor's size says nothing; its copper's box does
    if( aPad->GetShape( sizeLayer ) == PAD_SHAPE::CUSTOM )
    {
        const BOX2I bb = aPad->GetBoundingBox( sizeLayer );
        sz = VECTOR2I( bb.GetWidth(), bb.GetHeight() );
    }
    else if( aPad->GetOrientation().IsCardinal() )
    {
        if( aPad->GetOrientation().IsCardinal90() )
            std::swap( sz.x, sz.y );
    }
    else
    {
        const BOX2I bb = aPad->GetBoundingBox( sizeLayer );
        sz = VECTOR2I( bb.GetWidth(), bb.GetHeight() );
    }

    out.mutable_size()->set_x( sz.x );
    out.mutable_size()->set_y( sz.y );
    return out;
}


CompactItem describeTrack( const PCB_TRACK* aTrack )
{
    if( aTrack->Type() == PCB_VIA_T )
    {
        const PCB_VIA* via = static_cast<const PCB_VIA*>( aTrack );
        CompactItem    out = makeItem( IK_VIA, via, shortId( via ) );
        out.set_width( via->GetWidth( F_Cu ) );
        return out;
    }

    CompactItem out = makeItem( aTrack->Type() == PCB_ARC_T ? IK_ARC : IK_TRACK, aTrack,
                                shortId( aTrack ) );
    out.set_layer( LSET::Name( aTrack->GetLayer() ).ToStdString() );
    setPoint( out.mutable_pos(), aTrack->GetStart() );
    setPoint( out.mutable_end(), aTrack->GetEnd() );
    out.set_width( aTrack->GetWidth() );
    return out;
}


/// Distance from aPt to the item's copper/body, 0 when inside.
int64_t distanceTo( const BOARD_ITEM* aItem, const VECTOR2I& aPt )
{
    switch( aItem->Type() )
    {
    case PCB_TRACE_T:
    {
        const PCB_TRACK* t = static_cast<const PCB_TRACK*>( aItem );
        int64_t          d = SEG( t->GetStart(), t->GetEnd() ).Distance( aPt ) - t->GetWidth() / 2;
        return std::max<int64_t>( d, 0 );
    }

    case PCB_VIA_T:
    {
        const PCB_VIA* v = static_cast<const PCB_VIA*>( aItem );
        int64_t        d = ( v->GetPosition() - aPt ).EuclideanNorm() - v->GetWidth( F_Cu ) / 2;
        return std::max<int64_t>( d, 0 );
    }

    case PCB_FOOTPRINT_T:
    {
        // Body hull (pads + graphics, no text fields): text bboxes of large parts can
        // span half the board and make every neighbour look like it's "on top".
        const FOOTPRINT* fp = static_cast<const FOOTPRINT*>( aItem );
        SHAPE_POLY_SET   hull = fp->GetBoundingHull();

        if( hull.OutlineCount() == 0 )
            return fp->GetBoundingBox( false ).Distance( aPt );

        return KiROUND( std::sqrt( static_cast<double>( hull.SquaredDistance( aPt ) ) ) );
    }

    default:
        // Arcs, pads, zones: bounding box is a good enough, cheap bound.
        return aItem->GetBoundingBox().Distance( aPt );
    }
}

} // namespace


KICADD_HANDLER_PCB::KICADD_HANDLER_PCB( std::shared_ptr<PCB_CONTEXT> aContext ) :
        API_HANDLER(),
        m_context( std::move( aContext ) )
{
    // the project was just read with the board: what an edit from outside is told by
    if( const BOARD* b = m_context ? m_context->GetBoard() : nullptr; b && b->GetProject() )
        kicadd::diskstamp::Note( b->GetProject()->GetProjectFullName() );

    registerHandler<GetBoardSummary, BoardSummaryResponse>( &KICADD_HANDLER_PCB::handleGetBoardSummary );
    registerHandler<QueryRadius, QueryResponse>( &KICADD_HANDLER_PCB::handleQueryRadius );
    registerHandler<QueryNet, QueryResponse>( &KICADD_HANDLER_PCB::handleQueryNet );
    registerHandler<MoveDelta, MoveResponse>( &KICADD_HANDLER_PCB::handleMoveDelta );
    registerHandler<FpSetFields, MoveResponse>( &KICADD_HANDLER_PCB::handleSetFields );
    registerHandler<GetRules, RulesResponse>( &KICADD_HANDLER_PCB::handleGetRules );
    registerHandler<SetRules, RulesResponse>( &KICADD_HANDLER_PCB::handleSetRules );
    registerHandler<Zones, ZonesResponse>( &KICADD_HANDLER_PCB::handleZones );
    registerHandler<BoardOutline, BoardOutlineResponse>( &KICADD_HANDLER_PCB::handleBoardOutline );
    registerHandler<BoardTransform, BoardTransformResponse>( &KICADD_HANDLER_PCB::handleBoardTransform );
    registerHandler<Placement, PlacementResponse>( &KICADD_HANDLER_PCB::handlePlacement );
    registerHandler<PcbText, PcbTextResponse>( &KICADD_HANDLER_PCB::handlePcbText );
    registerHandler<BoardSetup, BoardSetupResponse>( &KICADD_HANDLER_PCB::handleBoardSetup );
    registerHandler<Impedance, ImpedanceResponse>( &KICADD_HANDLER_PCB::handleImpedance );
    registerHandler<PdnGeometry, PdnGeometryResponse>( &KICADD_HANDLER_PCB::handlePdnGeometry );
    registerHandler<NetTopology, NetTopologyResponse>( &KICADD_HANDLER_PCB::handleNetTopology );
    registerHandler<DeleteFootprints, MoveResponse>( &KICADD_HANDLER_PCB::handleDeleteFootprints );
    registerHandler<DeleteTracks, MoveResponse>( &KICADD_HANDLER_PCB::handleDeleteTracks );
    registerHandler<CleanupTracks, MoveResponse>( &KICADD_HANDLER_PCB::handleCleanupTracks );
    registerHandler<RouteTrack, RouteResponse>( &KICADD_HANDLER_PCB::handleRoute );
    registerHandler<RouteShort, RouteResponse>( &KICADD_HANDLER_PCB::handleRouteShort );
    registerHandler<AddTracks, AddTracksResponse>( &KICADD_HANDLER_PCB::handleAddTracks );
    registerHandler<FixThermals, FixThermalsResponse>( &KICADD_HANDLER_PCB::handleFixThermals );
    registerHandler<Fanout, FanoutResponse>( &KICADD_HANDLER_PCB::handleFanout );
    registerHandler<StitchVias, StitchViasResponse>( &KICADD_HANDLER_PCB::handleStitchVias );
    registerHandler<Teardrops, TeardropsResponse>( &KICADD_HANDLER_PCB::handleTeardrops );
    registerHandler<ExportFab, ExportFabResponse>( &KICADD_HANDLER_PCB::handleExportFab );
    registerHandler<RenderBoard, RenderBoardResponse>( &KICADD_HANDLER_PCB::handleRenderBoard );
    registerHandler<Render3D, Render3DResponse>( &KICADD_HANDLER_PCB::handleRender3D );
    registerHandler<ExportAssembly, ExportAssemblyResponse>( &KICADD_HANDLER_PCB::handleExportAssembly );
    registerHandler<BoardAudit, BoardAuditResponse>( &KICADD_HANDLER_PCB::handleBoardAudit );
    registerHandler<BoardDiff, BoardDiffResponse>( &KICADD_HANDLER_PCB::handleBoardDiff );
    registerHandler<SilkTidy, SilkTidyResponse>( &KICADD_HANDLER_PCB::handleSilkTidy );
    // LcscSearch: the server's own handler (KICADD_LCSC_RELAY), so it needs no board
    registerHandler<FpCreate, FpCreateResponse>( &KICADD_HANDLER_PCB::handleFpCreate );
    registerHandler<AddFootprint, MoveResponse>( &KICADD_HANDLER_PCB::handleAddFootprint );
    registerHandler<FetchLcsc, FetchLcscResponse>( &KICADD_HANDLER_PCB::handleFetchLcsc );
    registerHandler<SyncFromSchematic, SyncFromSchematicResponse>( &KICADD_HANDLER_PCB::handleSyncFromSchematic );
    registerHandler<AutoPlace, AutoPlaceResponse>( &KICADD_HANDLER_PCB::handleAutoPlace );
    registerHandler<AutoPlaceStatus, AutoPlaceResponse>( &KICADD_HANDLER_PCB::handleAutoPlaceStatus );
    registerHandler<Undo, HistoryResponse>( &KICADD_HANDLER_PCB::handleUndo );
    registerHandler<Redo, HistoryResponse>( &KICADD_HANDLER_PCB::handleRedo );
    registerHandler<GetHistory, HistoryResponse>( &KICADD_HANDLER_PCB::handleGetHistory );
    registerHandler<RefillGuard, RefillGuardResponse>( &KICADD_HANDLER_PCB::handleRefillGuard );
    registerHandler<GetCopilot, CopilotState>( &KICADD_HANDLER_PCB::handleGetCopilot );
    registerHandler<SetCopilotPaused, CopilotState>( &KICADD_HANDLER_PCB::handleSetCopilotPaused );
    registerHandler<DescribeItems, DescribeItemsResponse>( &KICADD_HANDLER_PCB::handleDescribeItems );
    registerHandler<CheckLocalDrc, LocalDrcResponse>( &KICADD_HANDLER_PCB::handleCheckLocalDrc );
    registerHandler<GetStateDigest, StateDigestResponse>( &KICADD_HANDLER_PCB::handleGetStateDigest );
    registerHandler<SetRatsnestDeferral, RatsnestDeferralResponse>(
            &KICADD_HANDLER_PCB::handleSetRatsnestDeferral );
    registerHandler<FlushRatsnest, FlushRatsnestResponse>( &KICADD_HANDLER_PCB::handleFlushRatsnest );
    registerHandler<VerifyConnectivity, VerifyConnectivityResponse>(
            &KICADD_HANDLER_PCB::handleVerifyConnectivity );
    registerHandler<kicadd::render::GetRenderSnapshot, kicadd::render::RenderSnapshot>(
            &KICADD_HANDLER_PCB::handleGetRenderSnapshot );
    registerHandler<kicadd::render::GetChanges, kicadd::render::RenderChanges>(
            &KICADD_HANDLER_PCB::handleGetChanges );
    registerHandler<kicadd::render::GetRatsnest, kicadd::render::Ratsnest>(
            &KICADD_HANDLER_PCB::handleGetRatsnest );
    registerHandler<kicadd::render::GetZoneFills, kicadd::render::ZoneFills>(
            &KICADD_HANDLER_PCB::handleGetZoneFills );
    registerHandler<kicadd::render::GetArt, kicadd::render::Art>( &KICADD_HANDLER_PCB::handleGetArt );

    if( board() )
        m_feed = std::make_unique<kicadd::RENDER_FEED>( board() );
}


KICADD_HANDLER_PCB::~KICADD_HANDLER_PCB()
{
    stopAutoPlace();
}


void KICADD_HANDLER_PCB::DetachBoard()
{
    stopAutoPlace();
    m_feed.reset();
    m_refillGuard = {};
    m_undo.clear();
    m_redo.clear();
    m_pendingNets.clear();
}


kicadd::RENDER_FEED* KICADD_HANDLER_PCB::feed()
{
    if( !m_feed && board() )
        m_feed = std::make_unique<kicadd::RENDER_FEED>( board() );

    return m_feed.get();
}


std::optional<ApiResponseStatus> KICADD_HANDLER_PCB::busy() const
{
    // the user's switch in the Co-pilot panel (phase 4 item 1)
    if( kicadd::COPILOT::Get().Paused() )
        return makeError( ApiStatusCode::AS_BUSY, kicadd::COPILOT::PausedMessage() );

    if( m_autoPlace )
    {
        return makeError( ApiStatusCode::AS_BUSY,
                          "auto_place is running on this board; the edit was not applied (wait for it, "
                          "or cancel it)" );
    }

    if( !m_context || m_context->CanAcceptApiCommands() )
        return std::nullopt;

    // say why (PCB_EDIT_FRAME::CanAcceptApiCommands' tests), so a refusal with no dialog in
    // sight can be told apart: a progress window, a tool left active
    std::string why = "the user is in an interactive tool (routing, moving, a dialog)";
    TOOL_MANAGER* mgr = m_context->GetToolManager();

    if( auto* frame = mgr ? dynamic_cast<PCB_BASE_EDIT_FRAME*>( mgr->GetToolHolder() ) : nullptr )
    {
        TOOL_BASE* tool = mgr->GetCurrentTool();

        if( !frame->IsEnabled() )
            why = "the editor window is disabled: a dialog or a progress window (loading libraries, "
                  "filling zones) is open";
        else if( frame->UndoRedoBlocked() )
            why = "the user is dragging or editing something";
        else if( tool && tool->GetName() != "common.InteractiveSelection"
                 && tool->GetName() != "pcbnew.PointEditor" )
            why = "the tool " + tool->GetName() + " is active in the editor (Esc ends it)";
        else
            why = "the editor is filling zones or routing";
    }

    return makeError( ApiStatusCode::AS_BUSY, "the editor is busy: " + why + "; the edit was not applied" );
}


bool KICADD_HANDLER_PCB::editorOwnsUndo() const
{
    // Same test as BOARD_COMMIT::Push, which keeps an undo list only with an editor frame
    TOOL_MANAGER* mgr = m_context ? m_context->GetToolManager() : nullptr;
    return mgr && dynamic_cast<PCB_BASE_FRAME*>( mgr->GetToolHolder() );
}


void KICADD_HANDLER_PCB::announce( const wxString& aWhat ) const
{
    kicadd::COPILOT::Get().Edit( aWhat );

    TOOL_MANAGER* mgr = m_context ? m_context->GetToolManager() : nullptr;

    // The commit has updated the view items; an API request (unlike a tool event) does not
    // repaint the canvas by itself.
    if( EDA_DRAW_FRAME* frame = mgr ? dynamic_cast<EDA_DRAW_FRAME*>( mgr->GetToolHolder() ) : nullptr )
    {
        frame->SetStatusText( aWhat );
        frame->GetCanvas()->Refresh();
    }
}


BOARD* KICADD_HANDLER_PCB::board() const
{
    return m_context ? m_context->GetBoard() : nullptr;
}


HANDLER_RESULT<BoardSummaryResponse>
KICADD_HANDLER_PCB::handleGetBoardSummary( const HANDLER_CONTEXT<GetBoardSummary>& aCtx )
{
    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    BoardSummaryResponse out;
    out.set_file( b->GetFileName().ToStdString() );
    out.set_footprints( static_cast<int>( b->Footprints().size() ) );

    int tracks = 0, vias = 0;
    std::map<std::tuple<std::string, int, int>, int> kinds;   // type, pad, drill -> vias

    for( const PCB_TRACK* t : b->Tracks() )
    {
        ( t->Type() == PCB_VIA_T ? vias : tracks )++;

        if( t->Type() != PCB_VIA_T )
            continue;

        const PCB_VIA* v = static_cast<const PCB_VIA*>( t );
        std::string    type;

        switch( v->GetViaType() )
        {
        case VIATYPE::THROUGH:  type = "through"; break;
        case VIATYPE::MICROVIA: type = "micro"; break;
        case VIATYPE::BLIND:    type = "blind"; break;
        default:                type = "buried"; break;
        }

        kinds[{ type, v->GetWidth( v->TopLayer() ), v->GetDrillValue() }]++;
    }

    std::vector<std::pair<std::tuple<std::string, int, int>, int>> kindRows( kinds.begin(), kinds.end() );
    std::stable_sort( kindRows.begin(), kindRows.end(), []( const auto& x, const auto& y ) { return x.second > y.second; } );

    for( const auto& [k, n] : kindRows )
    {
        ViaKind* vk = out.add_via_kinds();
        vk->set_type( std::get<0>( k ) );
        vk->set_size_nm( std::get<1>( k ) );
        vk->set_drill_nm( std::get<2>( k ) );
        vk->set_count( n );
    }

    out.set_thickness_nm( b->GetDesignSettings().GetBoardThickness() );

    out.set_tracks( tracks );
    out.set_vias( vias );
    out.set_zones( static_cast<int>( b->Zones().size() ) );
    out.set_nets( static_cast<int>( b->GetNetCount() ) );
    out.set_copper_layers( b->GetCopperLayerCount() );

    BOX2I bbox = b->ComputeBoundingBox( true, true );   // board outline
    setPoint( out.mutable_bbox_min(), bbox.GetOrigin() );
    setPoint( out.mutable_bbox_max(), bbox.GetEnd() );

    std::map<wxString, int> refs;

    for( const FOOTPRINT* fp : b->Footprints() )
    {
        // a board-only footprint without pads (a logo, a graphic) is not a part: its REF** is no clash
        if( fp->IsBoardOnly() && fp->Pads().empty() )
            continue;

        if( !fp->GetReference().IsEmpty() && !fp->GetReference().StartsWith( wxS( "#" ) ) )
            refs[fp->GetReference()]++;
    }

    for( const auto& [ref, n] : refs )
    {
        if( n > 1 )
            out.add_duplicate_refs( ref.ToStdString() + " x" + std::to_string( n ) );
    }

    out.set_agent_paused( kicadd::COPILOT::Get().Paused() );
    return out;
}


HANDLER_RESULT<QueryResponse>
KICADD_HANDLER_PCB::handleQueryRadius( const HANDLER_CONTEXT<QueryRadius>& aCtx )
{
    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    const QueryRadius& req = aCtx.Request;
    VECTOR2I           center;
    const FOOTPRINT*   anchorFp = nullptr;

    if( req.has_point() )
    {
        center = VECTOR2I( req.point().x(), req.point().y() );
    }
    else if( !req.reference().empty() )
    {
        anchorFp = b->FindFootprintByReference( wxString::FromUTF8( req.reference() ) );

        if( !anchorFp )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                              "unknown reference " + req.reference() ) );

        center = anchorFp->GetPosition();
    }
    else
    {
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                          "QueryRadius needs point or reference" ) );
    }

    if( req.radius() <= 0 )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "radius must be > 0" ) );

    if( !req.via_net().empty() )
    {
        if( std::optional<ApiResponseStatus> wait = busy() )
            return tl::unexpected( *wait );

        QueryResponse out;

        if( std::optional<std::string> err = viaSpots( b, center, req.radius(), req.via_net(),
                                                       req.limit() > 0 ? req.limit() : 8, out ) )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, *err ) );

        return out;
    }

    std::set<int> kinds( req.kinds().begin(), req.kinds().end() );

    if( kinds.empty() )
        kinds = { IK_FOOTPRINT, IK_PAD, IK_TRACK, IK_ARC, IK_VIA };

    auto want = [&]( ItemKind k ) { return kinds.count( k ) > 0; };

    // (item, bbox area): area breaks distance ties, so a module or heatsink whose body merely
    // contains the centre (distance 0) ranks after the small parts actually there.
    std::vector<std::pair<CompactItem, double>> hits;
    const int64_t                               radius = req.radius();

    auto consider = [&]( const BOARD_ITEM* aItem, auto&& aDescribe )
    {
        int64_t d = distanceTo( aItem, center );

        if( d <= radius )
        {
            CompactItem ci = aDescribe();
            ci.set_dist( d );

            if( req.with_ids() )
                ci.set_id( aItem->m_Uuid.AsStdString() );

            BOX2I bb = aItem->Type() == PCB_FOOTPRINT_T
                               ? static_cast<const FOOTPRINT*>( aItem )->GetBoundingBox( false )
                               : aItem->GetBoundingBox();
            hits.emplace_back( std::move( ci ), static_cast<double>( bb.GetArea() ) );
        }
    };

    for( const FOOTPRINT* fp : b->Footprints() )
    {
        // Cheap reject: the whole footprint is out of range, so are its pads.
        if( fp->GetBoundingBox( false ).Distance( center ) > radius )
            continue;

        if( want( IK_FOOTPRINT ) && fp != anchorFp )
            consider( fp, [&] { return describeFootprint( fp ); } );

        if( want( IK_PAD ) )
        {
            for( const PAD* pad : fp->Pads() )
                consider( pad, [&] { return describePad( pad ); } );
        }
    }

    for( const PCB_TRACK* t : b->Tracks() )
    {
        ItemKind k = t->Type() == PCB_VIA_T ? IK_VIA : t->Type() == PCB_ARC_T ? IK_ARC : IK_TRACK;

        if( want( k ) )
            consider( t, [&] { return describeTrack( t ); } );
    }

    if( want( IK_ZONE ) )
    {
        for( const ZONE* z : b->Zones() )
        {
            consider( z, [&]
                      {
                          CompactItem ci = makeItem( IK_ZONE, z, shortId( z ) );
                          ci.set_layer( LSET::Name( z->GetLayer() ).ToStdString() );
                          return ci;
                      } );
        }
    }

    std::stable_sort( hits.begin(), hits.end(),
                      []( const auto& a, const auto& b )
                      {
                          if( a.first.dist() != b.first.dist() )
                              return a.first.dist() < b.first.dist();

                          return a.second < b.second;
                      } );

    const int limit = req.limit() > 0 ? req.limit() : DEFAULT_RADIUS_LIMIT;

    // centred on a part: the part itself first (where it is, its side and rotation), then what
    // is around it
    if( anchorFp && want( IK_FOOTPRINT ) )
    {
        CompactItem self = describeFootprint( anchorFp );
        self.set_dist( 0 );

        if( req.with_ids() )
            self.set_id( anchorFp->m_Uuid.AsStdString() );

        hits.insert( hits.begin(), { std::move( self ), 0.0 } );
    }

    QueryResponse out;
    out.set_total( static_cast<int>( hits.size() ) );
    out.set_truncated( static_cast<int>( hits.size() ) > limit );

    for( size_t i = 0; i < hits.size() && static_cast<int>( i ) < limit; ++i )
        *out.add_items() = std::move( hits[i].first );

    return out;
}


HANDLER_RESULT<QueryResponse>
KICADD_HANDLER_PCB::handleQueryNet( const HANDLER_CONTEXT<QueryNet>& aCtx )
{
    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    std::string         why;
    const NETINFO_ITEM* net = kicadd::FindNetLoose( *b, aCtx.Request.net(), &why );

    if( !net || net->GetNetCode() <= 0 )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, why ) );

    const int code  = net->GetNetCode();
    const int limit = aCtx.Request.limit() > 0 ? aCtx.Request.limit() : DEFAULT_NET_LIMIT;

    QueryResponse out;
    int           total = 0;

    auto emit = [&]( CompactItem&& aItem )
    {
        if( total++ < limit )
            *out.add_items() = std::move( aItem );
    };

    for( const FOOTPRINT* fp : b->Footprints() )
    {
        for( const PAD* pad : fp->Pads() )
        {
            if( pad->GetNetCode() == code )
                emit( describePad( pad ) );
        }
    }

    for( const PCB_TRACK* t : b->Tracks() )
    {
        if( t->GetNetCode() == code )
            emit( describeTrack( t ) );
    }

    for( const ZONE* z : b->Zones() )
    {
        if( z->GetNetCode() == code )
        {
            CompactItem ci = makeItem( IK_ZONE, z, shortId( z ) );
            ci.set_layer( LSET::Name( z->GetLayer() ).ToStdString() );
            emit( std::move( ci ) );
        }
    }

    out.set_total( total );
    out.set_truncated( total > limit );
    return out;
}


void KICADD_HANDLER_PCB::runCommit( const std::function<std::vector<KIID>( BOARD_COMMIT& )>& aBuild,
                                    const wxString& aCommitMessage, MoveResponse& aOut )
{
    auto   t0 = std::chrono::steady_clock::now();
    BOARD* b = board();

    std::vector<FOOTPRINT*> report;

    {
        std::shared_ptr<CONNECTIVITY_DATA> conn = b->GetConnectivity();

        // Cleared on every exit path, so a failed commit can't leave the predicate installed.
        struct DEFERRAL_GUARD
        {
            CONNECTIVITY_DATA* c;
            ~DEFERRAL_GUARD() { c->SetRatsnestDeferral( nullptr ); }
        } deferralGuard{ conn.get() };

        // Large nets (GND, power) are the expensive part of the ratsnest on an unrouted or
        // half-routed board; defer them for the duration of this commit.
        if( m_deferLargeNets )
        {
            std::vector<int> padsPerNet( b->GetNetCount() + 1, 0 );

            for( const FOOTPRINT* fp : b->Footprints() )
            {
                for( const PAD* pad : fp->Pads() )
                {
                    int net = pad->GetNetCode();

                    if( net > 0 && net < (int) padsPerNet.size() )
                        padsPerNet[net]++;
                }
            }

            const int minPads = m_deferMinPads;
            conn->SetRatsnestDeferral(
                    [padsPerNet = std::move( padsPerNet ), minPads]( int aNet )
                    {
                        return aNet > 0 && aNet < (int) padsPerNet.size() && padsPerNet[aNet] > minPads;
                    } );
        }

        BOARD_COMMIT      commit( m_context->GetToolManager(), true, false );
        std::vector<KIID> ids = aBuild( commit );

        if( commit.Empty() )
            return;

        commit.Push( aCommitMessage );
        m_context->SetContentModified();
        announce( aCommitMessage );

        for( const KIID& id : ids )
        {
            BOARD_ITEM* item = b->ResolveItem( id, true );

            if( item && item->Type() == PCB_FOOTPRINT_T )
                report.push_back( static_cast<FOOTPRINT*>( item ) );
        }

        for( FOOTPRINT* fp : report )
        {
            fp->BuildCourtyardCaches();

            MoveResult* r = aOut.add_moved();
            r->set_ref( fp->GetReference().ToStdString() );
            setPoint( r->mutable_pos(), fp->GetPosition() );
            r->set_rot_decideg( fp->GetOrientation().AsTenthsOfADegree() );
            r->set_back( fp->IsFlipped() );
        }
    }

    aOut.set_elapsed_us( std::chrono::duration_cast<std::chrono::microseconds>(
                                 std::chrono::steady_clock::now() - t0 ).count() );
    {
        fillUnconnected( aOut, unconnectedNow( b, m_deferMinPads ) );
    }

    if( !report.empty() )
    {
        auto d0 = std::chrono::steady_clock::now();

        for( DrcViolation& v : kicadd::RunLocalDrc( b, report ) )
            *aOut.add_drc() = std::move( v );

        aOut.set_drc_us( std::chrono::duration_cast<std::chrono::microseconds>(
                                 std::chrono::steady_clock::now() - d0 ).count() );

        // a part moved into or out of a filled pour: the fill keeps its old shape (the local DRC
        // checks against that), so a clean answer is not the board's
        bool stale = false;

        for( const ZONE* zone : b->Zones() )
        {
            if( zone->GetIsRuleArea() || !zone->IsFilled() || stale )
                continue;

            for( FOOTPRINT* fp : report )
            {
                if( ( zone->GetLayerSet() & fp->GetLayerSet() ).any() && zone->GetBoundingBox().Intersects( fp->GetBoundingBox() ) )
                {
                    stale = true;
                    break;
                }
            }
        }

        aOut.set_on_unfilled_pour( stale );
    }
}


void KICADD_HANDLER_PCB::applyFootprintEdit( const std::vector<FOOTPRINT*>& aTargets,
                                             const std::function<void( FOOTPRINT* )>& aMutate,
                                             const wxString& aCommitMessage, MoveResponse& aOut )
{
    runCommit(
            [&]( BOARD_COMMIT& aCommit )
            {
                std::vector<KIID> ids;

                for( FOOTPRINT* fp : aTargets )
                {
                    aCommit.Modify( fp );
                    aMutate( fp );
                    ids.push_back( fp->m_Uuid );
                }

                return ids;
            },
            aCommitMessage, aOut );
}


KICADD_HANDLER_PCB::FP_STATE KICADD_HANDLER_PCB::stateOf( const FOOTPRINT* aFp, bool aWithFields, bool aWithText )
{
    FP_STATE st{ aFp->m_Uuid, aFp->GetPosition(), aFp->GetOrientation(), aFp->IsFlipped() };

    if( aWithText )
    {
        st.withText = true;

        for( const PCB_FIELD* field : aFp->GetFields() )
        {
            // every field: a rotation keeps upright texts readable (their angle is not just
            // turned with the part), so turning back does not bring them back
            if( field )
                st.texts.push_back( { field->GetName(), field->GetPosition(), field->GetTextAngle(), field->IsVisible() } );
        }

        // the footprint's own text items, by id ("#" + KIID: no field name starts with it)
        for( const BOARD_ITEM* item : aFp->GraphicalItems() )
        {
            if( item->Type() == PCB_TEXT_T )
                st.texts.push_back( { wxS( "#" ) + item->m_Uuid.AsString(), item->GetPosition(),
                                      static_cast<const PCB_TEXT*>( item )->GetTextAngle(),
                                      static_cast<const PCB_TEXT*>( item )->IsVisible() } );
        }
    }

    if( aWithFields )
    {
        st.withFields = true;
        st.attrs = aFp->GetAttributes();

        for( const PCB_FIELD* field : aFp->GetFields() )
        {
            if( field && field->GetId() != FIELD_T::FOOTPRINT )
                st.fields.emplace_back( field->GetName(), field->GetText() );
        }

        std::sort( st.fields.begin(), st.fields.end() );
    }

    return st;
}


void KICADD_HANDLER_PCB::setState( FOOTPRINT* aFp, const FP_STATE& aState, KIGFX::VIEW* aView )
{
    // Side first: a flip mirrors the orientation, which is then set exactly.
    if( aFp->IsFlipped() != aState.back )
        aFp->Flip( aFp->GetPosition(), FLIP_DIRECTION::LEFT_RIGHT );

    if( aFp->GetOrientation() != aState.orient )
        aFp->SetOrientation( aState.orient );

    if( aFp->GetPosition() != aState.pos )
        aFp->SetPosition( aState.pos );

    if( aState.withText )
    {
        for( const FP_STATE::TEXT_PLACE& t : aState.texts )
        {
            PCB_TEXT* text = nullptr;

            if( t.name.StartsWith( wxS( "#" ) ) )
            {
                for( BOARD_ITEM* item : aFp->GraphicalItems() )
                {
                    if( item->Type() == PCB_TEXT_T && wxS( "#" ) + item->m_Uuid.AsString() == t.name )
                        text = static_cast<PCB_TEXT*>( item );
                }
            }
            else
            {
                text = aFp->GetField( t.name );
            }

            if( text )
            {
                text->SetTextAngle( t.angle );
                text->SetPosition( t.pos );

                if( text->IsVisible() != t.visible )
                    text->SetVisible( t.visible );
            }
        }

        if( aView )
            aView->Update( aFp );
    }

    if( !aState.withFields )
        return;

    if( aView )
        aView->Remove( aFp );

    aFp->SetAttributes( aState.attrs );
    std::map<wxString, wxString> want( aState.fields.begin(), aState.fields.end() );

    std::vector<PCB_FIELD*> fields( aFp->GetFields().begin(), aFp->GetFields().end() );

    for( PCB_FIELD* field : fields )
    {
        if( !field || field->GetId() == FIELD_T::FOOTPRINT )
            continue;

        auto it = want.find( field->GetName() );

        if( it == want.end() )
        {
            if( !field->IsMandatory() )
            {
                aFp->Remove( field );
                delete field;
            }

            continue;
        }

        field->SetText( it->second );
        want.erase( it );
    }

    for( const auto& [name, text] : want )
        addUserField( aFp, name, text );

    if( aView )
        aView->Add( aFp );
}


KIGFX::VIEW* KICADD_HANDLER_PCB::view() const
{
    TOOL_MANAGER* mgr = m_context ? m_context->GetToolManager() : nullptr;
    return mgr && editorOwnsUndo() ? mgr->GetView() : nullptr;
}


void KICADD_HANDLER_PCB::addUserField( FOOTPRINT* aFp, const wxString& aName, const wxString& aText )
{
    // as BOARD_NETLIST_UPDATER adds one: hidden, on the fab layer, at the anchor
    PCB_FIELD* field = new PCB_FIELD( aFp, FIELD_T::USER );
    aFp->Add( field );
    field->SetName( aName );
    field->SetText( aText );
    field->SetVisible( false );
    field->SetLayer( aFp->GetLayer() == F_Cu ? F_Fab : B_Fab );
    field->SetPosition( aFp->GetPosition() );
    field->Rotate( aFp->GetPosition(), aFp->GetOrientation() );

    if( BOARD* b = aFp->GetBoard() )
        field->StyleFromSettings( b->GetDesignSettings(), true );
}


KICADD_HANDLER_PCB::FP_SNAPSHOT KICADD_HANDLER_PCB::detach( FOOTPRINT* aFp )
{
    FP_SNAPSHOT snap;
    snap.fp.reset( aFp );

    for( PAD* pad : aFp->Pads() )
    {
        snap.padNets.push_back( pad->GetNetCode() > 0 ? pad->GetNetname() : wxString() );
        pad->SetNet( NETINFO_LIST::OrphanedItem() );
    }

    aFp->SetParent( nullptr );
    return snap;
}


KICADD_HANDLER_PCB::FP_SNAPSHOT KICADD_HANDLER_PCB::copyOf( const FOOTPRINT* aFp )
{
    FOOTPRINT* copy = static_cast<FOOTPRINT*>( aFp->Clone() );   // same KIIDs
    FP_SNAPSHOT snap = detach( copy );                           // nets by name
    return snap;
}


bool KICADD_HANDLER_PCB::matches( const FOOTPRINT* aFp, const FP_SNAPSHOT& aSnap )
{
    const FOOTPRINT& s = *aSnap.fp;

    if( aFp->GetPosition() != s.GetPosition() || aFp->GetOrientation() != s.GetOrientation()
        || aFp->GetLayer() != s.GetLayer() || aFp->GetAttributes() != s.GetAttributes()
        || aFp->GetPath() != s.GetPath() || aFp->GetFPID() != s.GetFPID() || !( *aFp == s ) )
        return false;

    // the fields' layout too (the footprint's == leaves out where and how they show)
    const std::deque<PCB_FIELD*>& mine = aFp->GetFields();
    const std::deque<PCB_FIELD*>& theirs = s.GetFields();

    if( mine.size() != theirs.size() )
        return false;

    for( size_t f = 0; f < mine.size(); ++f )
    {
        const PCB_FIELD* a = mine[f];
        const PCB_FIELD* o = theirs[f];

        if( !a || !o )
        {
            if( a != o )
                return false;

            continue;
        }

        if( a->GetName() != o->GetName() || a->GetText() != o->GetText() || a->GetLayer() != o->GetLayer()
            || a->IsVisible() != o->IsVisible() || a->GetPosition() != o->GetPosition()
            || a->GetTextSize() != o->GetTextSize() || a->GetTextThickness() != o->GetTextThickness()
            || a->GetHorizJustify() != o->GetHorizJustify() || a->GetTextAngle() != o->GetTextAngle()
            || a->IsMirrored() != o->IsMirrored() )
            return false;
    }

    size_t i = 0;

    for( const PAD* pad : aFp->Pads() )
    {
        wxString net = pad->GetNetCode() > 0 ? pad->GetNetname() : wxString();

        if( i >= aSnap.padNets.size() || aSnap.padNets[i++] != net )
            return false;
    }

    return i == aSnap.padNets.size();
}


NETINFO_ITEM* KICADD_HANDLER_PCB::netFor( const wxString& aName, BOARD_COMMIT& aCommit, MoveResponse& aOut )
{
    BOARD* b = board();

    if( aName.IsEmpty() )
        return b->FindNet( NETINFO_LIST::UNCONNECTED );

    if( NETINFO_ITEM* net = b->FindNet( aName ) )
        return net;

    // Created earlier in this commit, not on the board until it's pushed.
    for( NETINFO_ITEM* pending : m_pendingNets )
    {
        if( pending->GetNetname() == aName )
            return pending;
    }

    NETINFO_ITEM* net = new NETINFO_ITEM( b, aName );

    // its net class by the name patterns (a new net is Default otherwise, until the board is
    // loaded again: the router would take Default's width and clearance, DRC the pattern's)
    if( b->GetDesignSettings().m_NetSettings )
        net->SetNetClass( b->GetDesignSettings().m_NetSettings->GetEffectiveNetClass( aName ) );

    aCommit.Add( net );
    m_pendingNets.push_back( net );
    aOut.add_created_nets( aName.ToStdString() );
    return net;
}


void KICADD_HANDLER_PCB::keepoutsChanged()
{
    BOARD* b = board();

    // The DRC engine makes a rule of every keepout when it starts and holds on to the zone: one
    // made since is not checked, one removed since is a pointer to nothing
    if( !b || !b->GetDesignSettings().m_DRCEngine )
        return;

    feed();   // it listens for one the editor's own undo takes out

    try
    {
        b->GetDesignSettings().m_DRCEngine->InitEngine( wxFileName( b->GetDesignRulesPath() ) );
    }
    catch( ... )
    {
        // a .kicad_dru that does not parse: run_drc reports it
    }
}


void KICADD_HANDLER_PCB::settleNewNets()
{
    BOARD* b = board();

    // A net matched by a class pattern gets a composite net class, made when it is first asked
    // for; the DRC engine compiles the classes it knows when it starts, so the router (which
    // takes its widths from the engine) gave the new net the board's minimum width: compile again
    if( !m_pendingNets.empty() && b && b->GetDesignSettings().m_DRCEngine )
    {
        try
        {
            b->GetDesignSettings().m_DRCEngine->InitEngine( wxFileName( b->GetDesignRulesPath() ) );
        }
        catch( ... )
        {
            // a .kicad_dru that does not parse: run_drc reports it
        }
    }

    m_pendingNets.clear();
}


FOOTPRINT* KICADD_HANDLER_PCB::instantiate( const FP_SNAPSHOT& aSnap, BOARD_COMMIT& aCommit, MoveResponse& aOut )
{
    FOOTPRINT* fp = static_cast<FOOTPRINT*>( aSnap.fp->Clone() );   // same KIIDs
    fp->SetParent( board() );

    size_t i = 0;

    for( PAD* pad : fp->Pads() )
    {
        pad->SetNet( netFor( i < aSnap.padNets.size() ? aSnap.padNets[i] : wxString(), aCommit, aOut ) );
        ++i;
    }

    return fp;
}


void KICADD_HANDLER_PCB::record( HISTORY_ENTRY&& aEntry )
{
    // kept in the project, not in the board file
    m_settingsEdited = m_settingsEdited || aEntry.rulesAfter || aEntry.setupAfter;
    m_undo.push_back( std::move( aEntry ) );
    m_redo.clear();

    if( m_undo.size() > MAX_HISTORY )
        m_undo.erase( m_undo.begin() );
}


namespace
{

std::string mmText( int64_t aNm )
{
    char buf[32];
    std::snprintf( buf, sizeof( buf ), "%+.2f", aNm / 1e6 );
    return buf;
}


std::string refList( const std::vector<std::string>& aRefs )
{
    std::string refs;

    for( size_t i = 0; i < aRefs.size() && i < 3; ++i )
        refs += ( i ? "," : "" ) + aRefs[i];

    if( aRefs.size() > 3 )
        refs += ",+" + std::to_string( aRefs.size() - 3 );

    return refs;
}


std::string refList( const std::vector<FOOTPRINT*>& aTargets )
{
    std::vector<std::string> refs;

    for( const FOOTPRINT* fp : aTargets )
        refs.push_back( fp->GetReference().ToStdString() );

    return refList( refs );
}


/// Label of a move/rotate/flip, computed before it is applied.
std::string describeMove( const std::vector<FOOTPRINT*>& aTargets, const VECTOR2I& aDelta, int aDrotDecideg,
                          bool aFlip )
{
    const std::string refs = refList( aTargets );
    std::string       label;

    if( aDelta.x || aDelta.y )
        label = "move " + refs + " " + mmText( aDelta.x ) + "," + mmText( aDelta.y ) + " mm";

    if( aDrotDecideg )
    {
        char buf[32];
        std::snprintf( buf, sizeof( buf ), "%+g", aDrotDecideg / 10.0 );
        label += ( label.empty() ? "rotate " + refs + " " : ", rotate " ) + std::string( buf ) + "°";
    }

    if( aFlip )
    {
        // Side after the flip (called before it: the label is the commit message), when all
        // targets end up on the same one.
        bool        back = !aTargets.empty() && !aTargets.front()->IsFlipped();
        bool        same = std::all_of( aTargets.begin(), aTargets.end(),
                                        [&]( const FOOTPRINT* fp ) { return !fp->IsFlipped() == back; } );
        std::string side = same ? ( back ? " to B.Cu" : " to F.Cu" ) : "";
        label += ( label.empty() ? "flip " + refs : ", flip" ) + side;
    }

    return label;
}


/// Next free "<prefix><n>" designator.
wxString nextReference( BOARD* aBoard, const wxString& aPrefix )
{
    long highest = 0;

    for( const FOOTPRINT* fp : aBoard->Footprints() )
    {
        const wxString& ref = fp->GetReference();
        long            n = 0;

        if( ref.StartsWith( aPrefix ) && ref.Mid( aPrefix.length() ).ToLong( &n ) && n > highest )
            highest = n;
    }

    return aPrefix + wxString::Format( wxS( "%ld" ), highest + 1 );
}


wxString referencePrefix( const wxString& aRef )
{
    size_t n = aRef.length();

    while( n > 0 && wxIsdigit( aRef[n - 1] ) )
        --n;

    return aRef.Left( n );
}


/// A footprint from the library table. The library is loaded first if it is not yet: the adapter
/// is made on first use and loads its libraries in the background, so one registered moments ago
/// (lib_create_footprint, lib_register) would not be found yet.
FOOTPRINT* loadFromTable( BOARD* aBoard, const LIB_ID& aLibId )
{
    try
    {
        FOOTPRINT_LIBRARY_ADAPTER* adapter = PROJECT_PCB::FootprintLibAdapter( nullptr /* ignored */ );
        const wxString             nick = aLibId.GetLibNickname().wx_str();

        if( adapter && !adapter->IsLibraryLoaded( nick ) )
            adapter->LoadLibraryEntry( nick );
    }
    catch( ... )
    {
    }

    return LoadFootprintFromProject( aBoard, aLibId );
}


/// The directories searched after the library table, in order.
std::vector<wxString> footprintDirectories()
{
    std::vector<wxString> dirs;

    if( const char* env = std::getenv( "KICADD_FOOTPRINT_DIRS" ) )
    {
#ifdef _WIN32
        wxStringTokenizer tok( wxString::FromUTF8( env ), wxS( ";" ) );
#else
        wxStringTokenizer tok( wxString::FromUTF8( env ), wxS( ":" ) );
#endif

        while( tok.HasMoreTokens() )
            dirs.push_back( tok.GetNextToken() );
    }

#ifndef _WIN32
    dirs.push_back( wxS( "/usr/share/kicad/footprints" ) );
#endif
    return dirs;
}


/// A footprint from a .pretty directory: the project's lcsc.pretty for LCSC:..., then
/// KICADD_FOOTPRINT_DIRS, then the system library.
std::unique_ptr<FOOTPRINT> loadFromDirectories( const BOARD* aBoard, const LIB_ID& aLibId, std::string& aSource )
{
    if( aLibId.GetLibNickname().compare( kicadd::lcsc::LIB_NICKNAME ) == 0 && aBoard
        && !aBoard->GetFileName().IsEmpty() )
    {
        wxFileName lib( wxFileName( aBoard->GetFileName() ).GetPath(), wxEmptyString );
        lib.AppendDir( wxS( "lcsc.pretty" ) );
        wxFileName file( lib.GetPath(), aLibId.GetLibItemName().wx_str(), wxS( "kicad_mod" ) );

        if( file.FileExists() )
        {
            try
            {
                PCB_IO_KICAD_SEXPR         io;
                std::unique_ptr<FOOTPRINT> fp = io.FootprintLoad( lib.GetPath(), aLibId.GetLibItemName().wx_str() );

                if( fp )
                {
                    aSource = file.GetFullPath().ToStdString();
                    return fp;
                }
            }
            catch( const IO_ERROR& )
            {
            }
        }
    }

    for( const wxString& dir : footprintDirectories() )
    {
        wxFileName lib( dir, wxEmptyString );
        lib.AppendDir( aLibId.GetLibNickname().wx_str() + wxS( ".pretty" ) );

        wxFileName file( lib.GetPath(), aLibId.GetLibItemName().wx_str(), wxS( "kicad_mod" ) );

        if( !file.FileExists() )
            continue;

        try
        {
            PCB_IO_KICAD_SEXPR         io;
            std::unique_ptr<FOOTPRINT> fp = io.FootprintLoad( lib.GetPath(), aLibId.GetLibItemName().wx_str() );

            if( fp )
            {
                aSource = file.GetFullPath().ToStdString();
                return fp;
            }
        }
        catch( const IO_ERROR& )
        {
        }
    }

    return nullptr;
}


/// A layer for a field of aFp: a layer name, or "silk" / "fab" for the part's side.
PCB_LAYER_ID fieldLayer( const BOARD* aBoard, const FOOTPRINT* aFp, const std::string& aName )
{
    std::string n = aName;
    std::transform( n.begin(), n.end(), n.begin(), ::tolower );

    if( n == "silk" || n == "silkscreen" )
        return aFp && aFp->IsFlipped() ? B_SilkS : F_SilkS;

    if( n == "fab" )
        return aFp && aFp->IsFlipped() ? B_Fab : F_Fab;

    PCB_LAYER_ID layer = aBoard->GetLayerID( wxString::FromUTF8( aName ) );

    if( layer == UNDEFINED_LAYER && n.size() > 2 )
    {
        // F.Silkscreen / F.SilkS, F.Fab / F.Fabrication: either name
        static const std::map<std::string, PCB_LAYER_ID> alias = { { "f.silks", F_SilkS }, { "b.silks", B_SilkS },
                                                                    { "f.silkscreen", F_SilkS }, { "b.silkscreen", B_SilkS },
                                                                    { "f.fab", F_Fab }, { "b.fab", B_Fab },
                                                                    { "f.fabrication", F_Fab }, { "b.fabrication", B_Fab } };
        auto it = alias.find( n );

        if( it != alias.end() )
            layer = it->second;
    }

    return layer;
}


/// pcb_set_fields: a field's layout (only what aLayout gives). Returns an error, empty when fine.
std::string applyFieldLayout( const BOARD* aBoard, FOOTPRINT* aFp, PCB_FIELD* aField, const FieldLayout& aLayout )
{
    auto nm = []( double aMm ) { return (int) std::llround( aMm * 1e6 ); };

    if( aLayout.has_layer() )
    {
        PCB_LAYER_ID layer = fieldLayer( aBoard, aFp, aLayout.layer() );

        if( layer == UNDEFINED_LAYER )
            return "no layer " + aLayout.layer() + " (a layer name, or silk / fab: the part's side)";

        aField->SetLayer( layer );
        aField->SetMirrored( IsBackLayer( layer ) );
    }

    if( aLayout.has_visible() )
        aField->SetVisible( aLayout.visible() );

    if( aLayout.at_size() == 2 )
        aField->SetPosition( aFp->GetPosition() + VECTOR2I( nm( aLayout.at( 0 ) ), nm( aLayout.at( 1 ) ) ) );
    else if( aLayout.at_size() )
        return "at is [dx, dy] mm from the part's origin";

    if( aLayout.has_size() )
    {
        if( aLayout.size() < 0.1 || aLayout.size() > 50 )
            return "size is the text height in mm (0.1 - 50)";

        aField->SetTextSize( VECTOR2I( nm( aLayout.size() ), nm( aLayout.size() ) ) );

        if( !aLayout.has_thickness() )
            aField->SetTextThickness( nm( aLayout.size() * 0.15 ) );
    }

    if( aLayout.has_thickness() )
    {
        if( aLayout.thickness() <= 0 || aLayout.thickness() > aField->GetTextHeight() / 1e6 )
            return "thickness is mm, more than 0 and at most the size";

        aField->SetTextThickness( nm( aLayout.thickness() ) );
    }

    if( aLayout.has_justify() )
    {
        if( aLayout.justify() == "left" )
            aField->SetHorizJustify( GR_TEXT_H_ALIGN_LEFT );
        else if( aLayout.justify() == "right" )
            aField->SetHorizJustify( GR_TEXT_H_ALIGN_RIGHT );
        else if( aLayout.justify() == "center" )
            aField->SetHorizJustify( GR_TEXT_H_ALIGN_CENTER );
        else
            return "justify is left, center or right";
    }

    if( aLayout.has_angle() )
        aField->SetTextAngle( EDA_ANGLE( aLayout.angle(), DEGREES_T ) );

    return std::string();
}


/// pcb_set_fields silk=: which of Reference and Value are on the silkscreen, the other on Fab
/// (shown there, for the assembly drawing). Returns an error, empty when fine.
std::string applySilkPreset( FOOTPRINT* aFp, const std::string& aPreset )
{
    const PCB_LAYER_ID silk = aFp->IsFlipped() ? B_SilkS : F_SilkS;
    const PCB_LAYER_ID fab = aFp->IsFlipped() ? B_Fab : F_Fab;
    bool               refOn = false, valueOn = false;

    if( aPreset == "ref_only" )
        refOn = true;
    else if( aPreset == "value_only" )
        valueOn = true;
    else if( aPreset == "both" )
        refOn = valueOn = true;
    else if( aPreset != "none" )
        return "silk is value_only, ref_only, both or none";

    for( auto [field, on] : { std::pair<PCB_FIELD*, bool>( &aFp->Reference(), refOn ), { &aFp->Value(), valueOn } } )
    {
        field->SetLayer( on ? silk : fab );
        field->SetMirrored( aFp->IsFlipped() );
        field->SetVisible( true );
    }

    return std::string();
}


/// A copy of a board footprint as a fresh, unplaced part: new KIIDs, no nets, front side, 0°.
std::unique_ptr<FOOTPRINT> copyAsNew( const FOOTPRINT* aSource )
{
    std::unique_ptr<FOOTPRINT> fp( static_cast<FOOTPRINT*>( aSource->Clone() ) );

    fp->SetUuid( KIID() );
    fp->RunOnChildren( []( BOARD_ITEM* aChild ) { aChild->ResetUuid(); }, RECURSE_MODE::RECURSE );
    fp->ClearAllNets();

    // a new part, placed by hand: not the schematic symbol the original belongs to (sync_pcb
    // would take the copy for that symbol)
    fp->SetPath( KIID_PATH() );
    fp->SetSheetname( wxEmptyString );
    fp->SetSheetfile( wxEmptyString );

    if( fp->IsFlipped() )
        fp->Flip( fp->GetPosition(), FLIP_DIRECTION::LEFT_RIGHT );

    fp->SetOrientation( ANGLE_0 );
    return fp;
}

} // namespace


HANDLER_RESULT<MoveResponse>
KICADD_HANDLER_PCB::handleSetFields( const HANDLER_CONTEXT<FpSetFields>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    MoveResponse                                         out;
    std::vector<std::pair<FOOTPRINT*, const FpFieldEdit*>> edits;
    std::map<const FOOTPRINT*, wxString>                 newRefs;   // the parts renumbered
    auto bad = [&]( const std::string& aMsg ) { return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, aMsg ) ); };
    auto at = []( const FOOTPRINT* aFp )
    {
        char buf[64];
        std::snprintf( buf, sizeof( buf ), "%.4g,%.4g", aFp->GetPosition().x / 1e6, aFp->GetPosition().y / 1e6 );
        return std::string( buf );
    };

    for( const FpFieldEdit& e : aCtx.Request.parts() )
    {
        std::optional<wxString> newRef;

        for( const auto& [name, text] : e.fields() )
        {
            std::string n = name;
            std::transform( n.begin(), n.end(), n.begin(), ::toupper );

            if( n == "FOOTPRINT" )
                return bad( e.ref() + ": " + name + " is not changed here" );

            if( n == "REFERENCE" )
            {
                newRef = wxString::FromUTF8( text ).Trim().Trim( false );

                if( newRef->IsEmpty() || newRef->Contains( wxS( " " ) ) )
                    return bad( e.ref() + ": Reference is a designator like R12" );
            }
        }

        std::vector<FOOTPRINT*> same;
        const wxString          wanted = wxString::FromUTF8( e.ref() );
        const bool              glob = wanted.find_first_of( wxS( "*?" ) ) != wxString::npos;

        if( glob && newRef )
            return bad( e.ref() + ": a pattern cannot be renumbered; give one reference" );

        for( FOOTPRINT* fp : b->Footprints() )
        {
            if( glob ? fp->GetReference().Matches( wanted ) : fp->GetReference() == wanted )
                same.push_back( fp );
        }

        if( same.empty() )
        {
            out.add_missing( e.ref() );
            continue;
        }

        // a pattern ("C*", "*"): the same edit on every part it matches
        if( glob )
        {
            for( FOOTPRINT* fp : same )
                edits.emplace_back( fp, &e );

            continue;
        }

        FOOTPRINT* fp = same.front();

        // Renumbering one of two parts of the same reference (a sync that added a second one):
        // the one that is not from the schematic, which keeps its symbol's reference
        if( newRef && same.size() > 1 )
        {
            auto byHand = std::find_if( same.begin(), same.end(), []( const FOOTPRINT* aFp ) { return aFp->GetPath().empty(); } );

            if( byHand != same.end() )
                fp = *byHand;

            out.add_notes( std::to_string( same.size() ) + " parts are " + e.ref() + ": renumbered the one at " + at( fp )
                           + ( fp->GetPath().empty() ? " (placed by hand, not from the schematic)" : "" ) );
        }

        if( newRef && *newRef != fp->GetReference() )
            newRefs[fp] = *newRef;

        edits.emplace_back( fp, &e );
    }

    // A new reference is one no other part has (or gives up in this same edit)
    for( const auto& [fp, ref] : newRefs )
    {
        for( const FOOTPRINT* other : b->Footprints() )
        {
            auto     moved = newRefs.find( other );
            wxString theirs = moved != newRefs.end() ? moved->second : other->GetReference();

            if( other != fp && theirs.CmpNoCase( ref ) == 0 )
            {
                return bad( fp->GetReference().ToStdString() + ": another part is " + ref.ToStdString() + " already (at "
                            + at( other ) + "); give a reference that is free" );
            }
        }

        if( !fp->GetPath().empty() )
        {
            out.add_notes( fp->GetReference().ToStdString() + " -> " + ref.ToStdString() + ": this part comes from the "
                           "schematic, where it is still " + fp->GetReference().ToStdString() + ": the next sync_pcb puts "
                           "that back. To keep the new reference, renumber the symbol (sch_set_fields), then sync_pcb" );
        }
    }

    if( edits.empty() )
        return out;

    // Layout and silk presets tried on a copy first: a bad one changes nothing
    bool layout = false;

    for( auto& [fp, e] : edits )
    {
        if( e->layout().empty() && e->silk().empty() )
            continue;

        layout = true;
        std::unique_ptr<FOOTPRINT> copy( static_cast<FOOTPRINT*>( fp->Clone() ) );
        std::string                err = e->silk().empty() ? std::string() : applySilkPreset( copy.get(), e->silk() );

        for( const auto& [name, text] : e->fields() )
        {
            if( !copy->GetField( wxString::FromUTF8( name ) ) )
                addUserField( copy.get(), wxString::FromUTF8( name ), wxString::FromUTF8( text ) );
        }

        for( const auto& [name, l] : e->layout() )
        {
            PCB_FIELD* f = copy->GetField( wxString::FromUTF8( name ) );

            if( !f )
                err = "no field " + name + " (give its text too to add it)";
            else if( err.empty() )
                err = applyFieldLayout( b, copy.get(), f, l );
        }

        if( !err.empty() )
            return bad( e->ref() + ": " + err );
    }

    HISTORY_ENTRY           entry;
    std::vector<FOOTPRINT*> targets;
    std::vector<FP_SNAPSHOT> was;

    for( auto& [fp, e] : edits )
    {
        // a layout is more than the fields' text: the parts kept whole (undo swaps them back)
        if( layout )
            was.push_back( copyOf( fp ) );
        else
            entry.before.push_back( stateOf( fp, true ) );

        targets.push_back( fp );
    }

    entry.label = "set fields of " + std::to_string( targets.size() ) + " footprint(s)";

    if( newRefs.size() == 1 )
        entry.label += " (" + newRefs.begin()->first->GetReference().ToStdString() + " is now " + newRefs.begin()->second.ToStdString() + ")";
    else if( !newRefs.empty() )
        entry.label += " (" + std::to_string( newRefs.size() ) + " renumbered)";

    std::map<const FOOTPRINT*, const FpFieldEdit*> byFp( edits.begin(), edits.end() );

    applyFootprintEdit( targets,
                        [&]( FOOTPRINT* fp )
                        {
                            const FpFieldEdit& e = *byFp[fp];
                            KIGFX::VIEW*       v = view();

                            if( v )
                                v->Remove( fp );

                            for( const auto& [name, text] : e.fields() )
                            {
                                wxString n = wxString::FromUTF8( name );

                                if( n.CmpNoCase( wxS( "Value" ) ) == 0 )
                                    fp->SetValue( wxString::FromUTF8( text ) );
                                else if( n.CmpNoCase( wxS( "Reference" ) ) == 0 )
                                    fp->SetReference( wxString::FromUTF8( text ).Trim().Trim( false ) );
                                else if( PCB_FIELD* f = fp->GetField( n ) )
                                    f->SetText( wxString::FromUTF8( text ) );
                                else
                                    addUserField( fp, n, wxString::FromUTF8( text ) );
                            }

                            for( const std::string& name : e.remove() )
                            {
                                PCB_FIELD* f = fp->GetField( wxString::FromUTF8( name ) );

                                if( f && !f->IsMandatory() )
                                {
                                    fp->Remove( f );
                                    delete f;
                                }
                            }

                            if( e.has_dnp() )
                                fp->SetDNP( e.dnp() );

                            if( e.has_exclude_from_bom() )
                                fp->SetExcludedFromBOM( e.exclude_from_bom() );

                            if( e.has_exclude_from_pos() )
                                fp->SetExcludedFromPosFiles( e.exclude_from_pos() );

                            if( !e.silk().empty() )
                                applySilkPreset( fp, e.silk() );

                            for( const auto& [name, l] : e.layout() )
                            {
                                if( PCB_FIELD* f = fp->GetField( wxString::FromUTF8( name ) ) )
                                    applyFieldLayout( b, fp, f, l );
                            }

                            if( v )
                                v->Add( fp );
                        },
                        wxString::FromUTF8( "Agent: " + entry.label ), out );

    // nothing different (every part was already so): no history entry, else an undo of it
    // "was already undone"
    bool changed = false;

    for( size_t i = 0; i < targets.size(); ++i )
        changed = changed || ( layout ? !matches( targets[i], was[i] ) : !( stateOf( targets[i], true ) == entry.before[i] ) );

    if( !changed )
    {
        out.add_notes( "nothing changed: every part was already so" );
        return out;
    }

    for( size_t i = 0; i < targets.size(); ++i )
    {
        if( layout )
            entry.replaced.emplace_back( was[i], copyOf( targets[i] ) );
        else
            entry.after.push_back( stateOf( targets[i], true ) );
    }

    out.set_history_label( entry.label );
    record( std::move( entry ) );
    return out;
}


HANDLER_RESULT<MoveResponse>
KICADD_HANDLER_PCB::handleMoveDelta( const HANDLER_CONTEXT<MoveDelta>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    const MoveDelta& req = aCtx.Request;

    if( !req.poses().empty() )
        return movePoses( req );

    if( req.refs().empty() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "MoveDelta needs refs" ) );

    MoveResponse            out;
    std::vector<FOOTPRINT*> targets;

    for( const std::string& ref : req.refs() )
    {
        if( FOOTPRINT* fp = b->FindFootprintByReference( wxString::FromUTF8( ref ) ) )
            targets.push_back( fp );
        else
            out.add_missing( ref );
    }

    const VECTOR2I  delta( req.dx(), req.dy() );
    const EDA_ANGLE drot( req.drot_decideg() / 10.0, DEGREES_T );
    const bool      changes = delta.x || delta.y || req.drot_decideg() || req.flip();

    HISTORY_ENTRY entry;

    for( const FOOTPRINT* fp : targets )
        entry.before.push_back( stateOf( fp, false, true ) );

    // Group pivot: centre of the bodies after the move (the move applies first).
    const bool group = req.group_pivot() && targets.size() > 1;
    VECTOR2I   pivot;

    if( group )
    {
        BOX2I box = targets.front()->GetBoundingBox( false );

        for( const FOOTPRINT* fp : targets )
            box.Merge( fp->GetBoundingBox( false ) );

        pivot = box.Centre() + delta;
    }

    const std::string label = changes ? describeMove( targets, delta, req.drot_decideg(), req.flip() )
                                      : std::string();

    applyFootprintEdit( changes ? targets : std::vector<FOOTPRINT*>(),
                        [&]( FOOTPRINT* fp )
                        {
                            if( delta.x != 0 || delta.y != 0 )
                                fp->Move( delta );

                            if( req.drot_decideg() != 0 )
                                fp->Rotate( group ? pivot : fp->GetPosition(), drot );

                            // Mirrored left-right: Flip swaps every layer of the footprint
                            // (copper padstacks, silk, fab, courtyard, mask, paste).
                            if( req.flip() )
                                fp->Flip( group ? pivot : fp->GetPosition(), FLIP_DIRECTION::LEFT_RIGHT );
                        },
                        wxString::FromUTF8( "Agent: " + label ), out );

    if( changes )
        notePairOrder( targets, out );

    if( !targets.empty() && changes )
    {
        for( const FOOTPRINT* fp : targets )
            entry.after.push_back( stateOf( fp, false, true ) );

        entry.label = label;
        out.set_history_label( entry.label );
        record( std::move( entry ) );
    }

    return out;
}


HANDLER_RESULT<MoveResponse> KICADD_HANDLER_PCB::movePoses( const MoveDelta& aReq )
{
    BOARD*                                          b = board();
    MoveResponse                                    out;
    std::vector<FOOTPRINT*>                         targets;
    std::map<const FOOTPRINT*, const PartPose*>     poseOf;

    for( const PartPose& p : aReq.poses() )
    {
        FOOTPRINT* fp = b->FindFootprintByReference( wxString::FromUTF8( p.ref() ) );

        if( !fp )
        {
            out.add_missing( p.ref() );
            continue;
        }

        if( poseOf.count( fp ) )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, p.ref() + " given twice" ) );

        // only parts that change: nothing to undo for the others
        const bool flip = p.has_back() && p.back() != fp->IsFlipped();
        const bool turn = p.has_rot_decideg() && std::lround( fp->GetOrientation().AsDegrees() * 10 ) != p.rot_decideg();
        const bool move = ( p.has_x() && p.x() != fp->GetPosition().x ) || ( p.has_y() && p.y() != fp->GetPosition().y );

        poseOf[fp] = &p;

        if( flip || turn || move )
            targets.push_back( fp );
    }

    if( targets.empty() )
        return out;

    HISTORY_ENTRY entry;

    for( const FOOTPRINT* fp : targets )
        entry.before.push_back( stateOf( fp, false, true ) );

    const std::string label = "place " + refList( targets );

    applyFootprintEdit( targets,
                        [&]( FOOTPRINT* fp )
                        {
                            const PartPose& p = *poseOf[fp];

                            // the side first (a flip mirrors around the anchor), then the
                            // orientation, then the place
                            if( p.has_back() && p.back() != fp->IsFlipped() )
                                fp->Flip( fp->GetPosition(), FLIP_DIRECTION::LEFT_RIGHT );

                            if( p.has_rot_decideg() )
                                fp->SetOrientation( EDA_ANGLE( p.rot_decideg() / 10.0, DEGREES_T ) );

                            VECTOR2I to = fp->GetPosition();

                            if( p.has_x() )
                                to.x = (int) p.x();

                            if( p.has_y() )
                                to.y = (int) p.y();

                            fp->SetPosition( to );
                        },
                        wxString::FromUTF8( "Agent: " + label ), out );

    notePairOrder( targets, out );

    for( const FOOTPRINT* fp : targets )
        entry.after.push_back( stateOf( fp, false, true ) );

    entry.label = label;
    out.set_history_label( entry.label );
    record( std::move( entry ) );

    // the references move along and end up on the neighbours: said, for silk_tidy at the end
    SilkTidy silk;

    for( const FOOTPRINT* fp : targets )
        silk.add_refs( fp->GetReference().ToStdString( wxConvUTF8 ) );

    for( const std::string& t : kicadd::SilkProblems( *b, silk ) )
        out.add_silk_problems( t );

    return out;
}


HANDLER_RESULT<MoveResponse>
KICADD_HANDLER_PCB::handleDeleteFootprints( const HANDLER_CONTEXT<DeleteFootprints>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    if( aCtx.Request.refs().empty() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "DeleteFootprints needs refs" ) );

    MoveResponse            out;
    std::vector<FOOTPRINT*> targets;

    for( const std::string& ref : aCtx.Request.refs() )
    {
        FOOTPRINT* fp = b->FindFootprintByReference( wxString::FromUTF8( ref ) );

        if( !fp )
            out.add_missing( ref );
        else if( std::find( targets.begin(), targets.end(), fp ) == targets.end() )
            targets.push_back( fp );
    }

    if( targets.empty() )
        return out;

    HISTORY_ENTRY entry;
    entry.label = "delete " + refList( targets );

    // their nets that nothing else is on go too (undo makes them again, by name, with the pads)
    std::vector<NETINFO_ITEM*> netsGone;
    {
        std::set<const FOOTPRINT*> leaving( targets.begin(), targets.end() );
        std::set<wxString>         candidates, used;

        for( const FOOTPRINT* fp : targets )
        {
            for( const PAD* pad : fp->Pads() )
            {
                if( pad->GetNetCode() > 0 )
                    candidates.insert( pad->GetNetname() );
            }
        }

        for( const FOOTPRINT* fp : b->Footprints() )
        {
            if( leaving.count( fp ) )
                continue;

            for( const PAD* pad : fp->Pads() )
                used.insert( pad->GetNetname() );
        }

        for( const PCB_TRACK* t : b->Tracks() )
            used.insert( t->GetNetname() );

        for( const ZONE* z : b->Zones() )
            used.insert( z->GetNetname() );

        for( const wxString& name : candidates )
        {
            if( NETINFO_ITEM* net = b->FindNet( name ); net && !used.count( name ) )
                netsGone.push_back( net );
        }
    }

    runCommit(
            [&]( BOARD_COMMIT& aCommit )
            {
                for( FOOTPRINT* fp : targets )
                {
                    out.add_removed( fp->GetReference().ToStdString() );
                    aCommit.Remove( fp );
                }

                for( NETINFO_ITEM* net : netsGone )
                {
                    out.add_removed_nets( net->GetNetname().ToStdString() );
                    aCommit.Remove( net );
                }

                return std::vector<KIID>();
            },
            wxString::FromUTF8( "Agent: " + entry.label ), out );

    // Headless commits keep no undo list, so the removed footprints are ours now: off the
    // board and out of connectivity (BOARD::Remove), they become the history's snapshots.
    // In the desktop editor the commit hands them to the editor's undo list (Ctrl+Z puts that
    // very object back), so the history keeps a copy instead.
    for( FOOTPRINT* fp : targets )
        entry.removed.push_back( detach( editorOwnsUndo() ? static_cast<FOOTPRINT*>( fp->Clone() ) : fp ) );

    out.set_history_label( entry.label );
    record( std::move( entry ) );
    return out;
}


HANDLER_RESULT<FpCreateResponse>
KICADD_HANDLER_PCB::handleFpCreate( const HANDLER_CONTEXT<FpCreate>& aCtx )
{
    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    std::string name, text, err;
    int         pads = 0;

    if( !kicadd::MakeFootprint( aCtx.Request, name, text, pads, err ) )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, err ) );

    if( name.find_first_of( ":/\\\"" ) != std::string::npos )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "name must not contain : / \\ \"" ) );

    wxString projectDir = b->GetProject() && !b->GetProject()->GetProjectPath().IsEmpty()
                                  ? b->GetProject()->GetProjectPath()
                                  : wxFileName( b->GetFileName() ).GetPath();
    wxFileName lib = wxFileName::DirName( projectDir );
    lib.AppendDir( wxS( "kicadd.pretty" ) );

    if( !lib.DirExists() && !wxFileName::Mkdir( lib.GetPath(), wxS_DIR_DEFAULT, wxPATH_MKDIR_FULL ) )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "cannot create " + lib.GetPath().ToStdString() ) );

    wxFileName file( lib.GetPath(), wxString::FromUTF8( name ), wxS( "kicad_mod" ) );

    if( file.FileExists() && !aCtx.Request.replace() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                          "kicadd:" + name + " exists already (replace=true overwrites it)" ) );

    {
        wxFFile out( file.GetFullPath(), wxS( "wb" ) );

        if( !out.IsOpened() || out.Write( text.data(), text.size() ) != text.size() )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "cannot write " + file.GetFullPath().ToStdString() ) );
    }

    FpCreateResponse out;

    // read it back: the file has to be one KiCad loads
    try
    {
        PCB_IO_KICAD_SEXPR         io;
        std::unique_ptr<FOOTPRINT> fp( io.FootprintLoad( lib.GetPath(), wxString::FromUTF8( name ) ) );

        if( !fp )
            throw std::runtime_error( "not loaded" );

        fp->BuildCourtyardCaches();
        BOX2I cy = fp->GetCourtyard( F_CrtYd ).BBox();
        out.mutable_courtyard()->set_x( cy.GetWidth() );
        out.mutable_courtyard()->set_y( cy.GetHeight() );
        out.set_pads( (int) fp->Pads().size() );
    }
    catch( const std::exception& e )
    {
        wxRemoveFile( file.GetFullPath() );
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, std::string( "footprint not made: " ) + e.what() ) );
    }
    catch( const IO_ERROR& e )
    {
        wxRemoveFile( file.GetFullPath() );
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "footprint not made: " + e.What().ToStdString() ) );
    }

    std::string note;

    switch( kicadd::AddProjectLibrary( projectDir, false, "kicadd", "${KIPRJMOD}/kicadd.pretty",
                                       "footprints made by KiCadD", note ) )
    {
    case kicadd::LIBTABLE_RESULT::ADDED:    out.set_registered( true ); break;
    case kicadd::LIBTABLE_RESULT::CONFLICT: note = "the project has another library named kicadd"; break;
    default: break;
    }

    kicadd::ReloadProjectLibrary( false, "kicadd" );
    out.set_lib_id( "kicadd:" + name );
    out.set_file( file.GetFullPath().ToStdString() );
    out.set_note( note );
    return out;
}


HANDLER_RESULT<ExportFabResponse>
KICADD_HANDLER_PCB::handleExportFab( const HANDLER_CONTEXT<ExportFab>& aCtx )
{
    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    if( aCtx.Request.check_only() )
    {
        ExportFabResponse out;

        for( const std::string& p : kicadd::FabProblems( b ) )
            out.add_problems( p );

        return out;
    }

    wxString dir = wxString::FromUTF8( aCtx.Request.dir() );
    wxFileName boardFile( b->GetFileName() );

    if( dir.IsEmpty() )
    {
        dir = boardFile.GetPath() + wxFileName::GetPathSeparator() + wxS( "fab" );
    }
    else if( !wxFileName( dir ).IsAbsolute() )
    {
        wxFileName d = wxFileName::DirName( dir );
        d.MakeAbsolute( boardFile.GetPath() );
        dir = d.GetPath();
    }

    ExportFabResponse out;
    std::string       err;

    if( !kicadd::ExportFab( b, dir, !aCtx.Request.no_zip(), out, err ) )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, err ) );

    return out;
}


HANDLER_RESULT<SilkTidyResponse>
KICADD_HANDLER_PCB::handleSilkTidy( const HANDLER_CONTEXT<SilkTidy>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    kicadd::SILK_PLAN plan = kicadd::PlanSilk( *b, aCtx.Request );
    SilkTidyResponse  out;

    out.set_checked( plan.checked );
    out.set_problems_before( plan.problemsBefore );
    out.set_problems_after( plan.problemsAfter );
    out.set_nearer_before( plan.nearerBefore );
    out.set_nearer_after( plan.nearerAfter );

    for( const std::string& s : plan.nearer )
        out.add_nearer( s );

    out.set_far_before( plan.farBefore );
    out.set_far_after( plan.farAfter );

    for( const std::string& s : plan.tooFar )
        out.add_too_far( s );

    for( const std::string& s : plan.onOutlines )
        out.add_on_outlines( s );

    for( const kicadd::SILK_MOVE& m : plan.moves )
    {
        if( !m.hide )
            out.add_moved( m.text );
    }

    for( const std::string& s : plan.stuck )
        out.add_stuck( s );

    for( const std::string& s : plan.hidden )
        out.add_hidden( s );

    if( aCtx.Request.dry_run() || plan.moves.empty() )
        return out;

    // one footprint may have two texts moving
    std::map<FOOTPRINT*, std::vector<const kicadd::SILK_MOVE*>> byFp;

    for( const kicadd::SILK_MOVE& m : plan.moves )
        byFp[m.fp].push_back( &m );

    HISTORY_ENTRY           entry;
    std::vector<FOOTPRINT*> targets;

    for( const auto& [fp, moves] : byFp )
    {
        entry.before.push_back( stateOf( fp, false, true ) );
        targets.push_back( fp );
    }

    entry.label = "silk tidy: " + std::to_string( plan.moves.size() - plan.hidden.size() ) + " text(s) moved"
                  + ( plan.hidden.empty() ? "" : ", " + std::to_string( plan.hidden.size() ) + " hidden" );

    MoveResponse ignored;
    applyFootprintEdit( targets,
                        [&]( FOOTPRINT* fp )
                        {
                            for( const kicadd::SILK_MOVE* m : byFp[fp] )
                            {
                                if( m->hide )
                                {
                                    m->field->SetVisible( false );
                                    continue;
                                }

                                m->field->SetTextAngle( m->angle );
                                m->field->SetPosition( m->pos );
                            }

                            if( KIGFX::VIEW* v = view() )
                                v->Update( fp );
                        },
                        wxString::FromUTF8( "Agent: " + entry.label ), ignored );

    for( FOOTPRINT* fp : targets )
        entry.after.push_back( stateOf( fp, false, true ) );

    out.set_history_label( entry.label );
    record( std::move( entry ) );
    return out;
}


HANDLER_RESULT<BoardDiffResponse>
KICADD_HANDLER_PCB::handleBoardDiff( const HANDLER_CONTEXT<BoardDiff>& aCtx )
{
    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    BoardDiffResponse out;
    std::string       err;

    if( !kicadd::DiffBoard( *b, aCtx.Request.file(), aCtx.Request.limit(), out, err ) )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, err ) );

    return out;
}


HANDLER_RESULT<BoardAuditResponse>
KICADD_HANDLER_PCB::handleBoardAudit( const HANDLER_CONTEXT<BoardAudit>& aCtx )
{
    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    BoardAuditResponse out;
    kicadd::AuditBoard( *b, aCtx.Request, out );
    return out;
}


HANDLER_RESULT<RenderBoardResponse>
KICADD_HANDLER_PCB::handleRenderBoard( const HANDLER_CONTEXT<RenderBoard>& aCtx )
{
    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    RenderBoardResponse out;
    std::string         err;
    RenderBoard         req = aCtx.Request;

    // a relative path is in the project's folder
    if( !req.path().empty() && !wxFileName( wxString::FromUTF8( req.path() ) ).IsAbsolute() )
    {
        wxFileName f( wxString::FromUTF8( req.path() ) );
        f.MakeAbsolute( wxFileName( b->GetFileName() ).GetPath() );
        req.set_path( f.GetFullPath().ToStdString( wxConvUTF8 ) );
    }

    if( !kicadd::RenderBoardPng( b, req, out, err ) )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, err ) );

    return out;
}


HANDLER_RESULT<MoveResponse>
KICADD_HANDLER_PCB::handleDeleteTracks( const HANDLER_CONTEXT<DeleteTracks>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    const DeleteTracks& req = aCtx.Request;
    const bool          byRegion = req.has_region_min() && req.has_region_max();

    if( !req.all() && req.nets().empty() && !byRegion && req.refs().empty() && req.ids().empty() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                          "DeleteTracks needs all, nets, region, refs or ids" ) );

    MoveResponse                out;
    std::set<const PCB_TRACK*>  match;
    std::set<wxString>          nets;

    // ids: a track's KIID or its start (query_* gives the first 8 characters)
    std::set<const PCB_TRACK*> fromIds;

    for( const std::string& id : req.ids() )
    {
        wxString want = wxString::FromUTF8( id ).Lower();
        int      found = 0;

        for( const PCB_TRACK* t : b->Tracks() )
        {
            if( !want.IsEmpty() && t->m_Uuid.AsString().Lower().StartsWith( want ) )
            {
                fromIds.insert( t );
                found++;
            }
        }

        if( found == 0 )
            out.add_missing( id + " (no track or via with that id)" );
        else if( found > 1 )
            out.add_missing( id + " (matches " + std::to_string( found ) + " items: give more of the id)" );
    }

    if( !req.ids().empty() && fromIds.empty() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no track or via has the ids given" ) );

    for( const std::string& n : req.nets() )
    {
        std::string why;

        if( const NETINFO_ITEM* net = kicadd::FindNetLoose( *b, n, &why ) )
            nets.insert( net->GetNetname() );
        else
            out.add_missing( why );
    }

    BOX2I region;

    if( byRegion )
    {
        VECTOR2I a( req.region_min().x(), req.region_min().y() );
        VECTOR2I c( req.region_max().x(), req.region_max().y() );
        region = BOX2I( a, c - a );
        region.Normalize();
    }

    // the filters given narrow each other (nets AND region AND refs); all alone takes everything
    std::set<const PCB_TRACK*> fromRefs;

    // refs: the copper running from their pads, through tracks and vias, up to the next pad
    if( !req.refs().empty() )
    {
        std::shared_ptr<CONNECTIVITY_DATA> conn = b->GetConnectivity();
        std::vector<const BOARD_CONNECTED_ITEM*> todo;

        for( const std::string& ref : req.refs() )
        {
            FOOTPRINT* fp = b->FindFootprintByReference( wxString::FromUTF8( ref ) );

            if( !fp )
            {
                out.add_missing( ref );
                continue;
            }

            for( const PAD* pad : fp->Pads() )
                todo.push_back( pad );
        }

        std::set<const FOOTPRINT*> mine;

        for( const BOARD_CONNECTED_ITEM* item : todo )
            mine.insert( item->GetParentFootprint() );

        while( !todo.empty() )
        {
            const BOARD_CONNECTED_ITEM* item = todo.back();
            todo.pop_back();

            // direct neighbours (CONNECTIVITY_DATA::GetConnectedItems gives the whole island)
            std::vector<BOARD_CONNECTED_ITEM*> adjacent;

            if( const CN_CONNECTIVITY_ALGO::ITEM_MAP_ENTRY* entry = conn->GetConnectivityAlgo()->FindItemEntry( item ) )
            {
                for( const CN_ITEM* cn : entry->GetItems() )
                {
                    for( const CN_ITEM* other : cn->ConnectedItems() )
                    {
                        BOARD_CONNECTED_ITEM* parent = other->Parent();

                        if( parent && parent != item && parent->Type() != PCB_ZONE_T
                            && std::find( adjacent.begin(), adjacent.end(), parent ) == adjacent.end() )
                        {
                            adjacent.push_back( parent );
                        }
                    }
                }
            }

            // a track that reaches another part's pad is the end of the connection: taken, but
            // not followed further (else a GND tree would go all the way round the board)
            if( item->Type() != PCB_PAD_T )
            {
                bool end = std::any_of( adjacent.begin(), adjacent.end(),
                                        [&]( const BOARD_CONNECTED_ITEM* n )
                                        {
                                            return n->Type() == PCB_PAD_T && !mine.count( n->GetParentFootprint() );
                                        } );

                if( end )
                    continue;
            }

            for( BOARD_CONNECTED_ITEM* next : adjacent )
            {
                KICAD_T type = next->Type();

                if( ( type == PCB_TRACE_T || type == PCB_ARC_T || type == PCB_VIA_T )
                    && fromRefs.insert( static_cast<PCB_TRACK*>( next ) ).second )
                {
                    todo.push_back( next );
                }
            }
        }
    }

    for( PCB_TRACK* t : b->Tracks() )
    {
        bool take = req.all() && req.nets().empty() && !byRegion && req.refs().empty() && req.ids().empty();

        if( !take )
        {
            take = ( req.nets().empty() || nets.count( t->GetNetname() ) )
                   && ( !byRegion || t->HitTest( region, false ) )
                   && ( req.refs().empty() || fromRefs.count( t ) )
                   && ( req.ids().empty() || fromIds.count( t ) );
        }

        if( take )
            match.insert( t );
    }

    std::vector<PCB_TRACK*> targets;
    int                     locked = 0;

    for( PCB_TRACK* t : b->Tracks() )     // board order: the same every time
    {
        if( !match.count( t ) )
            continue;

        if( req.keep_vias() && t->Type() == PCB_VIA_T )
            continue;

        if( t->IsLocked() && !req.include_locked() )
        {
            locked++;
            continue;
        }

        targets.push_back( t );
    }

    out.set_tracks_locked( locked );

    if( targets.empty() )
    {
        fillUnconnected( out, unconnectedNow( b, m_deferMinPads ) );
        return out;
    }

    // what goes, per net (most first): so a filter that took more than meant shows at once
    {
        std::map<wxString, std::pair<int, int>> perNet;   // tracks / arcs, vias

        for( PCB_TRACK* t : targets )
            ( t->Type() == PCB_VIA_T ? perNet[t->GetNetname()].second : perNet[t->GetNetname()].first )++;

        std::vector<std::pair<wxString, std::pair<int, int>>> rows( perNet.begin(), perNet.end() );
        std::sort( rows.begin(), rows.end(), []( const auto& x, const auto& y )
                   { return x.second.first + x.second.second > y.second.first + y.second.second; } );
        std::string list;

        for( size_t i = 0; i < rows.size() && i < 12; ++i )
        {
            const auto& [net, n] = rows[i];
            list += ( list.empty() ? "" : "; " ) + ( net.IsEmpty() ? std::string( "(no net)" ) : net.ToStdString( wxConvUTF8 ) ) + " "
                    + std::to_string( n.first ) + " track(s)" + ( n.second ? " " + std::to_string( n.second ) + " via(s)" : "" );
        }

        if( rows.size() > 12 )
            list += "; " + std::to_string( rows.size() - 12 ) + " more net(s)";

        out.add_notes( "deleted per net: " + list );
    }

    HISTORY_ENTRY entry;
    entry.label = "delete " + std::to_string( targets.size() ) + " track(s)/via(s)";

    for( PCB_TRACK* t : targets )
        entry.tracksRemoved.push_back( { nullptr, t->GetNetCode() > 0 ? t->GetNetname() : wxString() } );

    runCommit(
            [&]( BOARD_COMMIT& aCommit )
            {
                for( PCB_TRACK* t : targets )
                    aCommit.Remove( t );

                return std::vector<KIID>();
            },
            wxString::FromUTF8( "Agent: " + entry.label ), out );

    // As with footprints: headless, the removed tracks are ours now; in the editor its undo
    // list holds them, so the history keeps copies.
    for( size_t i = 0; i < targets.size(); ++i )
    {
        PCB_TRACK* t = editorOwnsUndo() ? static_cast<PCB_TRACK*>( targets[i]->Clone() ) : targets[i];
        t->SetNet( NETINFO_LIST::OrphanedItem() );
        t->SetParent( nullptr );
        entry.tracksRemoved[i].track.reset( t );
    }

    out.set_tracks_removed( (int) targets.size() );
    out.set_history_label( entry.label );
    record( std::move( entry ) );
    return out;
}


HANDLER_RESULT<MoveResponse>
KICADD_HANDLER_PCB::handleCleanupTracks( const HANDLER_CONTEXT<CleanupTracks>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    const CleanupTracks& req = aCtx.Request;
    std::set<wxString>   nets;

    for( const std::string& n : req.nets() )
    {
        wxString name = wxString::FromUTF8( n );

        if( !b->FindNet( name ) )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no net " + n + " on the board" ) );

        nets.insert( name );
    }

    // the tracks before (by id): a removed one goes back on undo, a lengthened one is put back as it was
    std::map<KIID, PCB_TRACK*>                 raw;
    std::map<KIID, std::unique_ptr<PCB_TRACK>> before;

    for( PCB_TRACK* t : b->Tracks() )
    {
        raw[t->m_Uuid] = t;
        before[t->m_Uuid].reset( static_cast<PCB_TRACK*>( t->Clone() ) );
    }

    std::vector<std::shared_ptr<CLEANUP_ITEM>> items;
    MoveResponse                               out;
    const int                                  unconnectedBefore = unconnectedNow( b, m_deferMinPads ).count;
    std::vector<std::string>                   detail;   // "<kind>: <id> <layer> x,y>x,y ..." (req.detail)
    std::set<PCB_TRACK*>                       overlapTrimmed;
    int                                        overlapRemoved = 0;

    auto pt = []( const VECTOR2I& p )
    {
        char buf[64];
        std::snprintf( buf, sizeof( buf ), "%.4g,%.4g", p.x / 1e6, p.y / 1e6 );
        return std::string( buf );
    };
    auto describe = [&]( const PCB_TRACK* t )
    {
        std::string s = t->m_Uuid.AsStdString().substr( 0, 8 ) + " " + LSET::Name( t->GetLayer() ).ToStdString();

        if( t->Type() == PCB_VIA_T )
            return s + " via @" + pt( t->GetPosition() ) + " [" + t->GetNetname().ToStdString() + "]";

        return s + " " + pt( t->GetStart() ) + ">" + pt( t->GetEnd() ) + " [" + t->GetNetname().ToStdString() + "]";
    };

    // Collinear tracks of one net on one layer partly over each other (a route laid from a track's
    // middle by an older KiCadD, an edit by hand): KiCad's cleaner joins only tracks that share an
    // end. The narrower (the shorter at one width) is trimmed to the other's end, or removed when
    // wholly inside it: the copper and what touches it stay as they were.
    auto overlapPass = [&]( BOARD_COMMIT* aCommit )
    {
        std::map<std::pair<int, int>, std::vector<PCB_TRACK*>> groups;   // (net, layer)

        for( PCB_TRACK* t : b->Tracks() )
        {
            if( t->Type() == PCB_TRACE_T && t->GetNetCode() > 0 && ( nets.empty() || nets.count( t->GetNetname() ) )
                && t->GetStart() != t->GetEnd() )
                groups[{ t->GetNetCode(), (int) t->GetLayer() }].push_back( t );
        }

        constexpr int TOL = 1000;   // 1 um

        // the tracks' ends as the pass trims them: a dry run trims these only, so it finds what
        // the real one does (beta.19: it saw the first trim only, the real run trimmed again)
        std::map<PCB_TRACK*, SEG> geo;

        for( auto& [key, ts] : groups )
        {
            for( PCB_TRACK* tr : ts )
                geo[tr] = SEG( tr->GetStart(), tr->GetEnd() );
        }

        auto describeNow = [&]( PCB_TRACK* aTrack )
        {
            const SEG& s = geo[aTrack];
            return aTrack->m_Uuid.AsStdString().substr( 0, 8 ) + " " + LSET::Name( aTrack->GetLayer() ).ToStdString() + " "
                   + pt( s.A ) + ">" + pt( s.B ) + " [" + aTrack->GetNetname().ToStdString() + "]";
        };

        for( auto& [key, ts] : groups )
        {
            std::set<PCB_TRACK*> gone;

            for( size_t i = 0; i < ts.size(); ++i )
            {
                for( size_t j = 0; j < ts.size(); ++j )
                {
                    PCB_TRACK* n = ts[i];   // the one trimmed
                    PCB_TRACK* w = ts[j];

                    if( i == j || gone.count( n ) || gone.count( w ) || n->IsLocked() )
                        continue;

                    const SEG&   ns = geo[n];
                    const SEG    ws = geo[w];
                    const double nLen = ns.Length(), wLen = ws.Length();

                    if( n->GetWidth() > w->GetWidth() || ( n->GetWidth() == w->GetWidth() && nLen > wLen )
                        || ( n->GetWidth() == w->GetWidth() && nLen == wLen && i > j ) )
                        continue;

                    // the same ends: KiCad's duplicate, counted there
                    if( ( ns.A == ws.A && ns.B == ws.B ) || ( ns.A == ws.B && ns.B == ws.A ) )
                        continue;

                    if( ws.LineDistance( ns.A ) > TOL || ws.LineDistance( ns.B ) > TOL )
                        continue;

                    const VECTOR2D d( ws.B - ws.A );
                    const double   len = d.EuclideanNorm();
                    auto           along = [&]( const VECTOR2I& p ) { return VECTOR2D( p - ws.A ).Dot( d ) / len; };
                    const double   a = along( ns.A ), e = along( ns.B );
                    const double   lo = std::max( std::min( a, e ), 0.0 ), hi = std::min( std::max( a, e ), len );

                    if( hi - lo <= TOL )
                        continue;   // end to end, or apart

                    const bool aIn = a >= -TOL && a <= len + TOL, eIn = e >= -TOL && e <= len + TOL;

                    if( !aIn && !eIn )
                        continue;   // a wider one inside a narrower, longer one: the narrower's copper is not all covered

                    const std::string was = describeNow( n );

                    if( aIn && eIn )
                    {
                        detail.push_back( "overlap, inside " + w->m_Uuid.AsStdString().substr( 0, 8 ) + ": " + was );
                        overlapRemoved++;
                        gone.insert( n );

                        if( aCommit )
                        {
                            b->Remove( n );
                            aCommit->Removed( n );
                        }

                        continue;
                    }

                    // the end inside w goes to w's end inside n
                    const bool     startIn = aIn;
                    const VECTOR2I outer = startIn ? ns.B : ns.A;
                    const double   o = along( outer );
                    const VECTOR2I to = o > len ? ws.B : ws.A;

                    detail.push_back( "overlap with " + w->m_Uuid.AsStdString().substr( 0, 8 ) + ", trimmed to " + pt( to ) + ": " + was );
                    overlapTrimmed.insert( n );

                    if( startIn )
                        geo[n].A = to;
                    else
                        geo[n].B = to;

                    if( aCommit )
                    {
                        aCommit->Modify( n );   // once per commit: later calls see it staged

                        if( startIn )
                            n->SetStart( to );
                        else
                            n->SetEnd( to );
                    }

                    // shorter now: against every other one again (it may run over the next piece
                    // of a split track too); each trim shortens it, so this ends
                    j = (size_t) -1;
                }
            }
        }
    };

    auto clean = [&]( BOARD_COMMIT& aCommit, bool aDryRun )
    {
        if( req.overlaps() )
            overlapPass( aDryRun ? nullptr : &aCommit );

        TRACKS_CLEANER cleaner( b, aCommit );

        if( !nets.empty() )
            cleaner.SetFilter( [&]( BOARD_CONNECTED_ITEM* aItem ) { return !nets.count( aItem->GetNetname() ); } );

        // (the definition's order: misconnected, vias, merge, unconnected, in pads, dangling vias)
        cleaner.CleanupBoard( aDryRun, &items, req.remove_shorts(), req.redundant_vias(), req.merge_collinear(),
                              req.remove_dangling(), req.tracks_in_pads(), req.dangling_vias() );

        // each one said (before the commit: the removed tracks still there to describe)
        if( req.detail() )
        {
            static const std::map<int, const char*> kind = {
                { CLEANUP_DUPLICATE_TRACK, "duplicate" }, { CLEANUP_MERGE_TRACKS, "merged" },
                { CLEANUP_ZERO_LENGTH_TRACK, "zero length" }, { CLEANUP_REDUNDANT_VIA, "via on a via" },
                { CLEANUP_DANGLING_TRACK, "dangling" }, { CLEANUP_DANGLING_VIA, "via on one layer" },
                { CLEANUP_TRACK_IN_PAD, "inside a pad" }, { CLEANUP_SHORTING_TRACK, "joins two nets" },
                { CLEANUP_SHORTING_VIA, "via joining two nets" } };

            for( const std::shared_ptr<CLEANUP_ITEM>& it : items )
            {
                auto        k = kind.find( it->GetErrorCode() );
                std::string l = std::string( k != kind.end() ? k->second : "other" ) + ": ";
                auto        r = raw.find( it->GetMainItemID() );

                if( r == raw.end() )
                    continue;

                PCB_TRACK* t = r->second;
                l += describe( t );

                if( auto aux = raw.find( it->GetAuxItemID() ); aux != raw.end() && aux->second != t )
                    l += " + " + aux->second->m_Uuid.AsStdString().substr( 0, 8 );

                // the pad it is in
                if( it->GetErrorCode() == CLEANUP_TRACK_IN_PAD )
                {
                    for( FOOTPRINT* fp : b->Footprints() )
                    {
                        for( PAD* pad : fp->Pads() )
                        {
                            if( pad->IsOnLayer( t->GetLayer() ) && pad->HitTest( t->GetStart(), 0 ) && pad->HitTest( t->GetEnd(), 0 ) )
                            {
                                l += " in " + fp->GetReference().ToStdString() + "." + pad->GetNumber().ToStdString();
                                break;
                            }
                        }
                    }
                }

                detail.push_back( l );
            }
        }
    };

    if( req.dry_run() )
    {
        BOARD_COMMIT commit( m_context->GetToolManager(), true, false );
        clean( commit, true );

        // a dry run marks what it would delete: unmarked again
        for( PCB_TRACK* t : b->Tracks() )
            t->ClearFlags( IS_DELETED );
    }
    else
    {
        runCommit(
                [&]( BOARD_COMMIT& aCommit )
                {
                    clean( aCommit, false );
                    return std::vector<KIID>();
                },
                wxS( "Agent: cleanup tracks" ), out );
    }

    // what it found, per kind
    std::map<int, int> byCode;

    for( const std::shared_ptr<CLEANUP_ITEM>& it : items )
        byCode[it->GetErrorCode()]++;

    static const std::map<int, const char*> what = {
        { CLEANUP_DUPLICATE_TRACK, "duplicate track(s)" }, { CLEANUP_MERGE_TRACKS, "collinear pair(s) merged" },
        { CLEANUP_ZERO_LENGTH_TRACK, "zero-length track(s)" }, { CLEANUP_REDUNDANT_VIA, "via(s) on another via" },
        { CLEANUP_DANGLING_TRACK, "dangling track(s)" }, { CLEANUP_DANGLING_VIA, "via(s) connecting one layer" },
        { CLEANUP_TRACK_IN_PAD, "track(s) inside a pad" }, { CLEANUP_SHORTING_TRACK, "track(s) joining two nets" },
        { CLEANUP_SHORTING_VIA, "via(s) joining two nets" } };
    std::string found;

    for( const auto& [code, n] : byCode )
    {
        auto it = what.find( code );
        found += ( found.empty() ? "" : ", " ) + std::to_string( n ) + " " + ( it != what.end() ? it->second : "other" );
    }

    if( !overlapTrimmed.empty() )
        found += ( found.empty() ? "" : ", " ) + std::to_string( overlapTrimmed.size() ) + " overlapping track(s) trimmed";

    if( overlapRemoved )
        found += ( found.empty() ? "" : ", " ) + std::to_string( overlapRemoved ) + " track(s) inside another removed";

    out.add_notes( ( req.dry_run() ? "would clean: " : "cleaned: " ) + ( found.empty() ? std::string( "nothing" ) : found ) );

    constexpr size_t SHOWN = 30;

    for( size_t i = 0; req.detail() && i < detail.size() && i < SHOWN; ++i )
        out.add_notes( "  " + detail[i] );

    if( req.detail() && detail.size() > SHOWN )
        out.add_notes( "  " + std::to_string( detail.size() - SHOWN ) + " more" );

    if( req.dry_run() )
    {
        fillUnconnected( out, unconnectedNow( b, m_deferMinPads ) );
        return out;
    }

    // the history: removed tracks back on undo; lengthened ones (a merge) swapped back whole
    HISTORY_ENTRY entry;
    entry.label = "cleanup tracks";
    int removed = 0, changed = 0;

    for( auto& [id, was] : before )
    {
        const wxString net = was->GetNetCode() > 0 ? was->GetNetname() : wxString();
        BOARD_ITEM*    now = b->ResolveItem( id, true );

        if( !now )
        {
            PCB_TRACK* t = editorOwnsUndo() ? was.release() : raw[id];
            t->SetNet( NETINFO_LIST::OrphanedItem() );
            t->SetParent( nullptr );
            entry.tracksRemoved.push_back( { std::shared_ptr<PCB_TRACK>( t ), net } );
            removed++;
        }
        else if( PCB_TRACK* t = static_cast<PCB_TRACK*>( now ); t->GetStart() != was->GetStart() || t->GetEnd() != was->GetEnd()
                                                                 || t->GetWidth() != was->GetWidth() )
        {
            PCB_TRACK* is = static_cast<PCB_TRACK*>( t->Clone() );
            was->SetNet( NETINFO_LIST::OrphanedItem() );
            was->SetParent( nullptr );
            is->SetNet( NETINFO_LIST::OrphanedItem() );
            is->SetParent( nullptr );
            entry.itemsChanged.emplace_back( HISTORY_ENTRY::ITEM_SNAPSHOT{ std::shared_ptr<BOARD_ITEM>( was.release() ), net },
                                             HISTORY_ENTRY::ITEM_SNAPSHOT{ std::shared_ptr<BOARD_ITEM>( is ), net } );
            changed++;
        }
    }

    out.set_tracks_removed( removed );
    out.set_changed( changed );

    if( out.unconnected() != unconnectedBefore )
        out.add_notes( "unconnected " + std::to_string( unconnectedBefore ) + " -> " + std::to_string( out.unconnected() ) );

    if( removed || changed )
    {
        out.set_history_label( entry.label );
        record( std::move( entry ) );
    }

    return out;
}


namespace
{

/// A route end: a pad ("U1.5"), or the copper at a point (a pad, track or via there; for the
/// far end also nothing: a free end).
std::string ptText( const VECTOR2I& aPos )
{
    char buf[64];
    std::snprintf( buf, sizeof( buf ), "%.4g,%.4g", aPos.x / 1e6, aPos.y / 1e6 );
    return buf;
}


struct ROUTE_END
{
    BOARD_CONNECTED_ITEM* item = nullptr;
    VECTOR2I              pos;
    std::string           name;
};


std::optional<ROUTE_END> resolveEnd( BOARD* aBoard, const RouteEnd& aEnd, PCB_LAYER_ID aLayer, int aNet,
                                     bool aFreeOk, std::string& aError, PCB_LAYER_ID aPrefer = UNDEFINED_LAYER )
{
    ROUTE_END out;

    if( !aEnd.pad().empty() )
    {
        const std::string& name = aEnd.pad();
        size_t             dot = name.rfind( '.' );
        FOOTPRINT*         fp = dot == std::string::npos
                                        ? nullptr
                                        : aBoard->FindFootprintByReference( wxString::FromUTF8( name.substr( 0, dot ) ) );
        PAD*               pad = fp ? fp->FindPadByNumber( wxString::FromUTF8( name.substr( dot + 1 ) ) ) : nullptr;

        if( !pad )
        {
            aError = "no pad " + name + ( dot == std::string::npos ? " (write REF.PAD, e.g. U1.5)" : "" );
            return std::nullopt;
        }

        out.item = pad;
        out.pos = pad->GetPosition();
        out.name = name;
        return out;
    }

    if( !aEnd.has_pos() )
    {
        aError = "an end needs pad or pos";
        return std::nullopt;
    }

    out.pos = VECTOR2I( aEnd.pos().x(), aEnd.pos().y() );
    out.name = ptText( out.pos );

    // The copper there: a pad, via or track (of the net, when it is known)
    BOARD_CONNECTED_ITEM* best = nullptr;
    int                   bestRank = 99;

    auto consider = [&]( BOARD_CONNECTED_ITEM* aItem, int aRank )
    {
        if( aNet > 0 && aItem->GetNetCode() != aNet )
            return;

        if( aLayer != UNDEFINED_LAYER && !aItem->IsOnLayer( aLayer ) )
            return;

        // the layer the route arrives on first (a track there over one on the other side)
        if( aPrefer != UNDEFINED_LAYER && !aItem->IsOnLayer( aPrefer ) )
            aRank += 10;

        if( aRank < bestRank && aItem->HitTest( out.pos, 0 ) )
        {
            best = aItem;
            bestRank = aRank;
        }
    };

    for( FOOTPRINT* fp : aBoard->Footprints() )
    {
        if( !fp->GetBoundingBox( false ).Contains( out.pos ) )
            continue;

        for( PAD* pad : fp->Pads() )
            consider( pad, 0 );
    }

    for( PCB_TRACK* t : aBoard->Tracks() )
        consider( t, t->Type() == PCB_VIA_T ? 1 : 2 );

    if( best )
    {
        out.item = best;

        // a via is entered at its centre, a pad where the point is (off the centre: a way out
        // between close pads), a track where the point is, on its axis
        if( best->Type() == PCB_VIA_T )
            out.pos = best->GetPosition();
        else if( best->Type() == PCB_TRACE_T )
            out.pos = static_cast<PCB_TRACK*>( best )->GetEffectiveShape( UNDEFINED_LAYER )->Centre() == out.pos
                              ? out.pos
                              : SEG( static_cast<PCB_TRACK*>( best )->GetStart(),
                                     static_cast<PCB_TRACK*>( best )->GetEnd() ).NearestPoint( out.pos );

        out.name = kicadd::route::Describe( best );

        if( best->Type() == PCB_TRACE_T || best->Type() == PCB_ARC_T
            || ( best->Type() == PCB_PAD_T && out.pos != best->GetPosition() ) )
            out.name += " @" + ptText( out.pos );

        return out;
    }

    if( !aFreeOk )
    {
        aError = "no copper" + std::string( aNet > 0 ? " of the net" : "" ) + " at " + out.name
                 + ( aLayer != UNDEFINED_LAYER ? " on " + LSET::Name( aLayer ).ToStdString() : std::string() );
        return std::nullopt;
    }

    return out;
}


void fillResult( RouteResult& aOut, const kicadd::route::RESULT& aRes )
{
    aOut.set_ok( aRes.ok );
    aOut.set_error( aRes.error );
    aOut.set_net( aRes.net );
    aOut.set_layer( aRes.layer );
    aOut.set_width( aRes.width );
    aOut.set_width_from( aRes.widthFrom );
    aOut.set_neck( aRes.neck );
    aOut.set_length( aRes.length );
    aOut.set_along( aRes.along );
    aOut.set_direct( aRes.direct );
    aOut.set_ends( aRes.ends );
    aOut.set_segments( aRes.segments );
    aOut.set_vias( aRes.vias );
    aOut.set_min_gap( aRes.minGap );
    aOut.set_gap_to( aRes.gapTo );
    aOut.set_blocked_by( aRes.blockedBy );
    aOut.set_stray( aRes.stray );

    if( aRes.strayAt )
    {
        aOut.mutable_stray_at()->set_x( aRes.strayAt->x );
        aOut.mutable_stray_at()->set_y( aRes.strayAt->y );
    }

    if( aRes.reached )
    {
        aOut.mutable_reached()->set_x( aRes.reached->x );
        aOut.mutable_reached()->set_y( aRes.reached->y );
    }

    if( aRes.blockerAt )
    {
        aOut.mutable_blocker_at()->set_x( aRes.blockerAt->x );
        aOut.mutable_blocker_at()->set_y( aRes.blockerAt->y );
    }

    if( aRes.blockedAt )
    {
        aOut.mutable_blocked_at()->set_x( aRes.blockedAt->x );
        aOut.mutable_blocked_at()->set_y( aRes.blockedAt->y );
    }

    if( aRes.viaAt && !aRes.viaBlockers.empty() )
    {
        aOut.mutable_via_at()->set_x( aRes.viaAt->x );
        aOut.mutable_via_at()->set_y( aRes.viaAt->y );
        aOut.set_via_diameter( aRes.viaDiameter );
        aOut.set_via_drill( aRes.viaDrill );
        aOut.set_via_radius( aRes.viaRadius );

        for( const DrcViolation& v : aRes.viaBlockers )
            *aOut.add_via_blockers() = v;

        for( const VECTOR2I& p : aRes.viaFree )
        {
            Point* f = aOut.add_via_free();
            f->set_x( p.x );
            f->set_y( p.y );
        }
    }
}

/// The pads and vias joined to aEnd (other than aEnd and aStart), nearest to aFrom first: other
/// ways to reach the same copper when aEnd itself can't be (a track on the far layer)
std::vector<BOARD_CONNECTED_ITEM*> alternatives( CONNECTIVITY_DATA& aConn, BOARD_CONNECTED_ITEM* aEnd,
                                                 const BOARD_CONNECTED_ITEM* aStart, const VECTOR2I& aFrom )
{
    std::vector<std::pair<long long, BOARD_CONNECTED_ITEM*>> alt;

    for( BOARD_CONNECTED_ITEM* item : aConn.GetConnectedItems( aEnd ) )
    {
        if( ( item->Type() == PCB_PAD_T || item->Type() == PCB_VIA_T ) && item != aEnd && item != aStart
            && item->GetNetCode() == aStart->GetNetCode() )
            alt.emplace_back( ( item->GetPosition() - aFrom ).EuclideanNorm(), item );
    }

    std::sort( alt.begin(), alt.end(), []( const auto& x, const auto& y ) { return x.first < y.first; } );

    std::vector<BOARD_CONNECTED_ITEM*> out;

    for( size_t i = 0; i < alt.size() && i < 4; ++i )
        out.push_back( alt[i].second );

    return out;
}

/// A track narrower than its class's out of a pad between close neighbours (a fine-pitch IC's
/// pin): the widest that leaves it, its width across plus twice the gap to the nearest other-net
/// pad of its footprint beside it less the clearance (a gap of exactly the clearance is enough),
/// and the point past the pad's end, towards aToward, where the class's width fits again.
/// width 0: no neck needed (the class's fits, no neighbour), or none would leave it.
struct NECK
{
    int      width = 0;
    int      full = 0;   // the class's width, after the neck
    VECTOR2I exit;
    double   reach = 0;  // nm from the pad's centre to exit
    std::string pad;
    std::string cls;     // "netclass 'Power'"
};

NECK neckOf( BOARD* aBoard, const BOARD_CONNECTED_ITEM* aItem, const VECTOR2I& aToward )
{
    NECK out;

    if( !aItem || aItem->Type() != PCB_PAD_T )
        return out;

    const PAD*       pad = static_cast<const PAD*>( aItem );
    const FOOTPRINT* fp = pad->GetParentFootprint();

    if( !fp || pad->GetAttribute() != PAD_ATTRIB::SMD )
        return out;

    const BOARD_DESIGN_SETTINGS& bds = aBoard->GetDesignSettings();
    const NETCLASS*              nc = pad->GetEffectiveNetClass();
    const int full = nc && nc->HasTrackWidth() ? nc->GetTrackWidth() : bds.GetCurrentTrackWidth();
    int       clr = std::max( nc && nc->HasClearance() ? nc->GetClearance() : 0, bds.m_MinClearance );

    // its long axis (a QFN's pin points in and out along it) and its width across
    const BOX2I  box = pad->GetBoundingBox();
    const bool   alongX = box.GetWidth() >= box.GetHeight();
    const double across = alongX ? box.GetHeight() : box.GetWidth();
    const double len = alongX ? box.GetWidth() : box.GetHeight();

    if( full <= across )
        return out;

    const PCB_LAYER_ID           layer = pad->GetPrincipalLayer();
    const std::shared_ptr<SHAPE> mine = pad->GetEffectiveShape( layer );
    double                       gap = HUGE_VAL;

    for( const PAD* q : fp->Pads() )
    {
        if( q == pad || ( q->GetNetCode() > 0 && q->GetNetCode() == pad->GetNetCode() ) || !q->IsOnLayer( layer ) )
            continue;

        // beside it (across its axis), within reach
        const VECTOR2I d = q->GetPosition() - pad->GetPosition();

        if( std::abs( alongX ? d.x : d.y ) > len / 2 || std::abs( alongX ? d.y : d.x ) > full + across + 2 * clr )
            continue;

        int actual = 0;

        if( mine->Collide( q->GetEffectiveShape( layer ).get(), (int) ( full + clr ), &actual ) )
        {
            gap = std::min( gap, (double) actual );

            if( const NETCLASS* qc = q->GetEffectiveNetClass(); qc && qc->HasClearance() )
                clr = std::max( clr, qc->GetClearance() );
        }
    }

    if( gap == HUGE_VAL )
        return out;

    // the widest that fits, to 10 um (a gap of exactly the clearance passes)
    const int widest = (int) std::floor( ( across + 2 * ( gap - clr ) ) / 10000.0 ) * 10000;

    if( widest >= full || widest < std::max( bds.m_TrackMinWidth, 10000 ) )
        return out;

    // out past the pad's end on the side of aToward (else away from the part's middle)
    VECTOR2D axis = alongX ? VECTOR2D( 1, 0 ) : VECTOR2D( 0, 1 );
    double   side = ( VECTOR2D( aToward ) - VECTOR2D( pad->GetPosition() ) ).Dot( axis );

    if( std::abs( side ) < 1000 )
        side = ( VECTOR2D( pad->GetPosition() ) - VECTOR2D( fp->GetPosition() ) ).Dot( axis );

    out.width = widest;
    out.full = full;
    out.reach = len / 2 + clr + full / 2.0 + 20000;
    out.exit = pad->GetPosition() + VECTOR2I( KiROUND( axis.x * out.reach * ( side < 0 ? -1 : 1 ) ),
                                              KiROUND( axis.y * out.reach * ( side < 0 ? -1 : 1 ) ) );
    out.pad = fp->GetReference().ToStdString() + "." + pad->GetNumber().ToStdString();
    out.cls = nc ? "netclass '" + nc->GetName().ToStdString() + "'" : "the board's track width";
    return out;
}


/// Necks a request (its width not asked) out of its start pad and into its end pad where the
/// class's width does not fit between their neighbours; the note for the result.
std::string applyNecks( BOARD* aBoard, kicadd::route::REQUEST& aReq, bool aEnd = true, std::string* aClass = nullptr )
{
    if( aReq.width > 0 )
        return "";

    std::string note;
    const VECTOR2I firstAim = aReq.stops.empty() ? aReq.to : aReq.stops.front().pos;
    NECK           a = neckOf( aBoard, aReq.fromItem, firstAim );

    if( a.width > 0 )
    {
        aReq.width = a.width;

        // a waypoint nearer than the neck's end: the class width from there
        if( !aReq.stops.empty() && ( VECTOR2D( aReq.stops.front().pos ) - VECTOR2D( aReq.from ) ).EuclideanNorm() <= a.reach + 100000 )
            aReq.stops.front().widthAfter = a.full;
        else if( ( VECTOR2D( aReq.to ) - VECTOR2D( aReq.from ) ).EuclideanNorm() > a.reach + 100000 )
            aReq.stops.insert( aReq.stops.begin(), kicadd::route::STOP{ a.exit, UNDEFINED_LAYER, false, a.full } );

        char buf[64];
        std::snprintf( buf, sizeof( buf ), "%.2f mm out of ", a.width / 1e6 );
        note = buf + a.pad;

        if( aClass )
            *aClass = a.cls;
    }

    if( aEnd && aReq.toItem )
    {
        const VECTOR2I lastAim = aReq.stops.empty() ? aReq.from : aReq.stops.back().pos;
        NECK           z = neckOf( aBoard, aReq.toItem, lastAim );

        if( z.width > 0 && ( VECTOR2D( aReq.to ) - VECTOR2D( lastAim ) ).EuclideanNorm() > z.reach + 100000 )
        {
            aReq.stops.push_back( kicadd::route::STOP{ z.exit, UNDEFINED_LAYER, false, z.width } );
            char buf[64];
            std::snprintf( buf, sizeof( buf ), "%.2f mm into ", z.width / 1e6 );
            note += ( note.empty() ? "" : ", " ) + std::string( buf ) + z.pad;
        }
    }

    return note;
}

} // namespace


HANDLER_RESULT<RouteResponse> KICADD_HANDLER_PCB::handleRoute( const HANDLER_CONTEXT<RouteTrack>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    const RouteTrack& req = aCtx.Request;
    std::string       err;

    auto layerOf = [&]( const std::string& aName, PCB_LAYER_ID& aLayer ) -> bool
    {
        aLayer = UNDEFINED_LAYER;

        if( aName.empty() )
            return true;

        int id = b->GetLayerID( wxString::FromUTF8( aName ) );

        if( id < 0 || !IsCopperLayer( id ) || !b->IsLayerEnabled( ToLAYER_ID( id ) ) )
        {
            err = "no copper layer " + aName;
            return false;
        }

        aLayer = ToLAYER_ID( id );
        return true;
    };

    kicadd::route::REQUEST r;
    r.strict = req.strict();

    if( !layerOf( req.layer(), r.layer ) )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, err ) );

    std::optional<ROUTE_END> from = resolveEnd( b, req.from(), r.layer, 0, false, err );

    if( !from )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "from: " + err ) );

    std::optional<ROUTE_END> to;

    // to the net's own pour: spots in its fill, nearest first, tried in turn below (a via must fit
    // at the end when the pour is on another layer)
    struct ZONE_SPOT
    {
        VECTOR2I     pos;
        PCB_LAYER_ID layer;
        double       cost;
    };

    std::vector<ZONE_SPOT> zoneSpots;
    PCB_LAYER_ID           zoneStart = UNDEFINED_LAYER;
    PCB_LAYER_ID           endInVia = UNDEFINED_LAYER;   // to zone: the last stop's via is the way into the pour
    bool                   viaOnly = false;              // ... and it is on the start: just that via

    // the layer a route starting on aStart is on after stops [0, aCount): "other" as the router
    // takes it with no end item (the other outer layer)
    auto layerAfter = [&]( PCB_LAYER_ID aStart, int aCount )
    {
        PCB_LAYER_ID l = aStart;

        for( int i = 0; i < aCount && i < req.stops_size(); ++i )
        {
            const std::string& v = req.stops( i ).via_to();

            if( v == "other" )
                l = l == F_Cu ? B_Cu : F_Cu;
            else if( !v.empty() && b->GetLayerID( wxString::FromUTF8( v ) ) >= 0 )
                l = ToLAYER_ID( b->GetLayerID( wxString::FromUTF8( v ) ) );
        }

        return l;
    };

    if( req.has_to() && req.to().zone() )
    {
        const int net = from->item->GetNetCode();
        zoneStart = r.layer != UNDEFINED_LAYER ? r.layer
                    : from->item->IsOnLayer( F_Cu ) ? F_Cu
                    : from->item->IsOnLayer( B_Cu ) ? B_Cu
                                                    : from->item->GetLayer();
        const int inset = std::max( (int) req.width(), b->GetDesignSettings().GetCurrentViaSize() ) / 2 + 100000;
        bool      inIt = false;

        for( ZONE* z : b->Zones() )
        {
            if( z->GetIsRuleArea() || z->GetNetCode() != net )
                continue;

            for( PCB_LAYER_ID l : z->GetLayerSet().CuStack() )
            {
                if( !z->HasFilledPolysForLayer( l ) )
                    continue;

                SHAPE_POLY_SET fill = z->GetFilledPolysList( l )->CloneDropTriangulation();

                if( l == zoneStart && fill.Contains( from->pos ) )
                    inIt = true;

                fill.Inflate( -inset, CORNER_STRATEGY::ROUND_ALL_CORNERS, ARC_LOW_DEF );

                if( fill.OutlineCount() == 0 )
                    continue;

                const double viaCost = l == zoneStart ? 0 : 0.5e6;   // a via costs a little

                // the nearest point of the fill, then points round the start at 0.5 mm steps
                VECTOR2I nearest;
                fill.SquaredDistance( from->pos, false, &nearest );

                if( fill.Contains( from->pos ) )
                    nearest = from->pos;

                if( l == zoneStart || !from->item->HitTest( nearest, inset + 100000 ) )
                    zoneSpots.push_back( { nearest, l, ( VECTOR2D( nearest ) - VECTOR2D( from->pos ) ).EuclideanNorm() + viaCost } );

                // a grid over 6 mm round the start (0.4 mm steps): every point inside the fill
                fill.BuildBBoxCaches();

                for( int gx = -15; gx <= 15; ++gx )
                {
                    for( int gy = -15; gy <= 15; ++gy )
                    {
                        const VECTOR2I p = from->pos + VECTOR2I( gx * 400000, gy * 400000 );

                        // a via clear of the start pad (no via in an SMD pad: it wicks the solder)
                        const bool viaInPad = l != zoneStart && from->item->HitTest( p, inset + 100000 );

                        if( fill.Contains( p ) && !viaInPad )
                            zoneSpots.push_back( { p, l, ( VECTOR2D( p ) - VECTOR2D( from->pos ) ).EuclideanNorm() + viaCost } );
                    }
                }
            }
        }

        // in its pour already: with stops (a via to the other side's pour, e.g. for a starved
        // thermal) go there; without, there is nothing to route
        if( inIt && req.stops_size() == 0 )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                              "to zone: " + from->name + " is already in its pour on "
                                              + LSET::Name( zoneStart ).ToStdString()
                                              + " (the fill joins it; refill_zones). For more copper to it (a starved "
                                                "thermal): waypoints [[x, y, \"B.Cu\"]] go to the pour on that layer through a via" ) );

        if( inIt )
            std::erase_if( zoneSpots, [&]( const ZONE_SPOT& z ) { return z.layer == zoneStart; } );

        // the last stop a via, the net's pour there on a layer it goes to (the one named; "other":
        // any but the one the route is on, a through via reaches them all): the route ends in that
        // via, not in a via there and another one further on
        if( req.stops_size() > 0 && !req.stops( req.stops_size() - 1 ).via_to().empty() )
        {
            const RouteStop&   last = req.stops( req.stops_size() - 1 );
            const VECTOR2I     at( last.pos().x(), last.pos().y() );
            const PCB_LAYER_ID before = layerAfter( zoneStart, req.stops_size() - 1 );
            const int          named = last.via_to() == "other" ? -1 : b->GetLayerID( wxString::FromUTF8( last.via_to() ) );

            for( ZONE* z : b->Zones() )
            {
                if( z->GetIsRuleArea() || z->GetNetCode() != net || endInVia != UNDEFINED_LAYER )
                    continue;

                for( PCB_LAYER_ID l : z->GetLayerSet().CuStack() )
                {
                    if( l == before || ( named >= 0 && l != named ) || !z->HasFilledPolysForLayer( l ) )
                        continue;

                    SHAPE_POLY_SET fill = z->GetFilledPolysList( l )->CloneDropTriangulation();
                    fill.Inflate( -inset, CORNER_STRATEGY::ROUND_ALL_CORNERS, ARC_LOW_DEF );

                    if( fill.OutlineCount() && fill.Contains( at ) )
                    {
                        endInVia = l;
                        break;
                    }
                }
            }

            if( endInVia != UNDEFINED_LAYER )
            {
                zoneSpots = { { at, endInVia, 0 } };
                viaOnly = req.stops_size() == 1 && ( at - from->pos ).EuclideanNorm() < 10000;
            }
        }

        // the last layer change asked for decides where the route arrives: the pour there
        // (a pour spot on another layer read as "-> pour F.Cu ... F.Cu -> B.Cu")
        for( int i = req.stops_size() - 1; i >= 0; --i )
        {
            const std::string& to = req.stops( i ).via_to();

            if( to.empty() || to == "other" )
                continue;

            const int id = b->GetLayerID( wxString::FromUTF8( to ) );

            if( id >= 0 && std::any_of( zoneSpots.begin(), zoneSpots.end(), [&]( const ZONE_SPOT& z ) { return z.layer == id; } ) )
                std::erase_if( zoneSpots, [&]( const ZONE_SPOT& z ) { return z.layer != id; } );

            break;
        }

        if( zoneSpots.empty() )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                              "to zone: " + from->item->GetNetname().ToStdString( wxConvUTF8 )
                                              + " has no filled pour (zones create, then refill_zones)" ) );

        // the via asked for is where it goes in: no other spots
        if( endInVia != UNDEFINED_LAYER )
            zoneSpots.resize( 1 );

        std::stable_sort( zoneSpots.begin(), zoneSpots.end(), []( const ZONE_SPOT& x, const ZONE_SPOT& y ) { return x.cost < y.cost; } );

        // the nearest 24 at least 0.5 mm apart (a blocked spot's neighbour is likely blocked too)
        std::vector<ZONE_SPOT> spread;

        for( const ZONE_SPOT& s : zoneSpots )
        {
            if( spread.size() >= 24 )
                break;

            bool close = std::any_of( spread.begin(), spread.end(), [&]( const ZONE_SPOT& q )
                                      { return q.layer == s.layer && ( VECTOR2D( q.pos ) - VECTOR2D( s.pos ) ).EuclideanNorm() < 0.5e6; } );

            if( !close )
                spread.push_back( s );
        }

        zoneSpots = std::move( spread );

        const ZONE_SPOT& first = zoneSpots.front();
        to = ROUTE_END{ nullptr, first.pos, "pour " + LSET::Name( first.layer ).ToStdString() + " @" + ptText( first.pos ) };
    }
    else if( req.has_to() && ( !req.to().pad().empty() || req.to().has_pos() ) )
    {
        // the layer the route is on when it gets there: the one asked for, unless a waypoint
        // changes layer on the way
        const bool   layerChange = std::any_of( req.stops().begin(), req.stops().end(),
                                                []( const RouteStop& s ) { return !s.via_to().empty(); } );
        PCB_LAYER_ID prefer = layerChange ? UNDEFINED_LAYER : r.layer;

        to = resolveEnd( b, req.to(), UNDEFINED_LAYER, from->item->GetNetCode(), true, err, prefer );

        if( !to )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "to: " + err ) );
    }
    else
    {
        // The nearest unrouted connection of the start (its ratsnest line)
        std::shared_ptr<CONNECTIVITY_DATA> conn = b->GetConnectivity();
        RN_NET*                            rn = conn->GetRatsnestForNet( from->item->GetNetCode() );
        unsigned                           best = UINT_MAX;

        for( const CN_EDGE& edge : rn ? rn->GetEdges() : std::vector<CN_EDGE>() )
        {
            std::shared_ptr<const CN_ANCHOR> a = edge.GetSourceNode(), z = edge.GetTargetNode();

            if( !a || !z || a->Dirty() || z->Dirty() )
                continue;

            std::shared_ptr<const CN_ANCHOR> other = a->Parent() == from->item ? z : z->Parent() == from->item ? a : nullptr;

            if( other && other->Parent() && edge.GetLength() < best )
            {
                best = edge.GetLength();
                to = ROUTE_END{ other->Parent(), other->Pos(), kicadd::route::Describe( other->Parent() ) };

                if( other->Parent()->Type() == PCB_PAD_T || other->Parent()->Type() == PCB_VIA_T )
                    to->pos = other->Parent()->GetPosition();
                else
                    to->name += " @" + ptText( to->pos );
            }
        }

        if( !to )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                              from->name + " has no unrouted connection: give `to`" ) );
    }

    r.fromItem = from->item;
    r.from = from->pos;
    r.toItem = to->item;
    r.to = to->pos;
    r.width = (int) req.width();

    for( const RouteStop& st : req.stops() )
    {
        // the last via, when the route ends in it (to zone): the end itself
        if( endInVia != UNDEFINED_LAYER && &st == &req.stops( req.stops_size() - 1 ) )
            break;

        kicadd::route::STOP stop;
        stop.pos = VECTOR2I( st.pos().x(), st.pos().y() );

        if( st.via_to() == "other" )
            stop.otherSide = true;
        else if( !layerOf( st.via_to(), stop.viaTo ) )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, err ) );

        r.stops.push_back( stop );
    }

    // the class's width not fitting out of / into a fine-pitch pad: a neck there (width not asked)
    const kicadd::route::REQUEST plain = r;
    std::string                  neckClass;
    const std::string            neck = viaOnly ? std::string() : applyNecks( b, r, true, &neckClass );

    RouteResponse                 out;
    kicadd::route::SESSION        session( b );
    kicadd::route::RESULT         res;

    if( viaOnly )
    {
        // a via on the start point (a track's end, a spot in a pad's copper): only that via
        const NETINFO_ITEM* ni = from->item->GetNet();
        const NETCLASS*     nc = ni ? ni->GetNetClass() : nullptr;
        const BOARD_DESIGN_SETTINGS& bds = b->GetDesignSettings();
        const int dia = nc && nc->HasViaDiameter() ? nc->GetViaDiameter() : bds.GetCurrentViaSize();
        const int drill = nc && nc->HasViaDrill() ? nc->GetViaDrill() : bds.GetCurrentViaDrill();

        res = session.PlaceVia( from->pos, from->item->GetNetCode(), dia, drill );
        res.layer = LSET::Name( zoneStart ).ToStdString() + " -> " + LSET::Name( endInVia ).ToStdString();

        if( !res.ok )
        {
            // the rules it would break are said with it (explainVia below)
            res.error = "no room for a via at " + ptText( from->pos );
            res.drc.clear();
        }

        to = ROUTE_END{ nullptr, from->pos, "via into the pour " + LSET::Name( endInVia ).ToStdString() + " @" + ptText( from->pos ) };
    }
    else if( !zoneSpots.empty() )
    {
        // each spot in turn until one is reached; the first failure is the one said
        std::optional<kicadd::route::RESULT> firstFail;
        const PCB_LAYER_ID arrive = layerAfter( zoneStart, (int) r.stops.size() );

        for( const ZONE_SPOT& spot : zoneSpots )
        {
            r.to = spot.pos;
            r.toItem = nullptr;
            r.layer = zoneStart;
            // a via at the end only to a layer the route is not on by then (a waypoint's via may
            // have taken it there)
            r.endViaTo = spot.layer != arrive ? spot.layer : UNDEFINED_LAYER;
            res = session.Route( r );

            if( res.ok )
            {
                to = ROUTE_END{ nullptr, spot.pos, ( endInVia != UNDEFINED_LAYER ? "via into the pour " : "pour " )
                                                           + LSET::Name( spot.layer ).ToStdString() + " @" + ptText( spot.pos ) };
                break;
            }

            if( !firstFail )
                firstFail = res;
        }

        if( !res.ok && firstFail )
        {
            res = *firstFail;
            res.error += " (and " + std::to_string( zoneSpots.size() - 1 ) + " other spot(s) in the pour)";
        }
    }
    else
    {
        res = session.Route( r );
    }

    // The end taken from the ratsnest can't be reached (a track on the other layer): the pads and
    // vias joined to it may be
    const bool autoTo = !( req.has_to() && ( !req.to().pad().empty() || req.to().has_pos() || req.to().zone() ) );

    if( !res.ok && autoTo && to->item && plain.stops.empty() )
    {
        for( BOARD_CONNECTED_ITEM* alt : alternatives( *b->GetConnectivity(), to->item, from->item, from->pos ) )
        {
            r = plain;
            r.toItem = alt;
            r.to = alt->GetPosition();
            applyNecks( b, r );
            kicadd::route::RESULT attempt = session.Route( r );

            if( attempt.ok )
            {
                res = attempt;
                to = ROUTE_END{ alt, alt->GetPosition(), kicadd::route::Describe( alt ) };

                if( alt->Type() != PCB_PAD_T )
                    to->name += " @" + ptText( alt->GetPosition() );
                break;
            }
        }
    }

    RouteResult*                  rr = out.add_results();

    if( res.ok && !neck.empty() )
    {
        res.neck = neck;

        if( res.widthFrom == "asked" )
            res.widthFrom = neckClass.empty() ? "netclass" : neckClass;
    }

    // a via that did not fit: what is in its way, and where one would (in the pour it goes into)
    auto inPour = [&]( const VECTOR2I& aPos )
    {
        for( ZONE* z : b->Zones() )
        {
            if( !z->GetIsRuleArea() && z->GetNetCode() == from->item->GetNetCode() && z->IsOnLayer( endInVia )
                && z->HasFilledPolysForLayer( endInVia ) && z->GetFilledPolysList( endInVia )->Contains( aPos ) )
                return true;
        }

        return false;
    };

    explainVia( b, session, from->item, res,
                endInVia != UNDEFINED_LAYER ? std::function<bool( const VECTOR2I& )>( inPour ) : nullptr );

    rr->set_from( from->name );
    rr->set_to( to->name );
    fillResult( *rr, res );

    for( const DrcViolation& v : res.drc )
        *out.add_drc() = v;

    out.set_dry_run( req.dry_run() );

    // Not put on the board: a dry run, a failure, or tracks that would break a rule (the router
    // keeps clearances; this is the check that it did)
    if( !res.ok || req.dry_run() )
    {
        fillUnconnected( out, unconnectedNow( b, m_deferMinPads ) );
        return out;
    }

    commitRoutes( session.TakeAdded(), session.Replaced(),
                  "route " + res.net + " " + from->name + " -> " + to->name, out );
    return out;
}


namespace
{

/// "R9.1" for a pad, else the router's description and where: "track GND (B.Cu) @12.5,30",
/// "via GND @14,30"
std::string endName( const BOARD_CONNECTED_ITEM* aItem, const VECTOR2I& aPos )
{
    if( aItem && aItem->Type() == PCB_PAD_T )
    {
        const PAD* pad = static_cast<const PAD*>( aItem );
        return pad->GetParentFootprint()->GetReference().ToStdString() + "." + pad->GetNumber().ToStdString();
    }

    return kicadd::route::Describe( aItem ) + " @" + ptText( aPos );
}


/// Where a route enters an item: a pad's or via's centre, else the anchor
VECTOR2I entry( const BOARD_CONNECTED_ITEM* aItem, const VECTOR2I& aAnchor )
{
    if( aItem->Type() == PCB_PAD_T || aItem->Type() == PCB_VIA_T )
        return aItem->GetPosition();

    return aAnchor;
}


bool throughAll( const BOARD_CONNECTED_ITEM* aItem )
{
    return ( aItem->GetLayerSet() & LSET::AllCuMask() ).count() > 1;
}


/// Where a via must not go: under an SMD IC with an exposed / thermal pad (a pad inside the
/// others, as a QFN's), the box of its pads: on the pad, or between it and the pad ring. An IC
/// without one (an LQFP) has a free body: vias there are the usual escape of a back-side part.
std::vector<BOX2I> icBodies( BOARD* aBoard )
{
    std::vector<BOX2I> out;

    for( FOOTPRINT* fp : aBoard->Footprints() )
    {
        const auto& pads = fp->Pads();

        if( pads.size() < 3 )
            continue;

        bool exposed = false;

        for( const PAD* p : pads )
        {
            // the exposed pad is SMD (its thermal vias, PTH pads of the same number, are not others)
            if( p->GetAttribute() != PAD_ATTRIB::SMD )
                continue;

            BOX2I  others;
            bool   any = false;
            double biggest = 0;   // of the other pads: an exposed pad is much bigger (not a BGA's inner ball)

            for( const PAD* q : pads )
            {
                if( q != p && q->GetNumber() != p->GetNumber() )
                {
                    biggest = std::max( biggest, (double) q->GetBoundingBox().GetArea() );

                    if( !any )
                        others = BOX2I( q->GetPosition() );
                    else
                        others.Merge( q->GetPosition() );

                    any = true;
                }
            }

            const VECTOR2I c = p->GetPosition();
            exposed |= any && (double) p->GetBoundingBox().GetArea() >= 2 * biggest && c.x > others.GetLeft() && c.x < others.GetRight() && c.y > others.GetTop()
                       && c.y < others.GetBottom();
        }

        if( !exposed )
            continue;

        BOX2I box;

        for( size_t i = 0; i < pads.size(); ++i )
        {
            if( i == 0 )
                box = pads[i]->GetBoundingBox();
            else
                box.Merge( pads[i]->GetBoundingBox() );
        }

        out.push_back( box );
    }

    return out;
}

/// Free spots for a through via of aNetItem's net within aRadius of aCenter, nearest first, at
/// least one via diameter apart. A spot is free when a via placed there breaks no rule (the
/// router's quick look, then SESSION::ViaBlockers: hole to hole too), it is inside the outline,
/// off every pad (no via-in-pad) and aWanted (when given) takes it.
struct VIA_SPOTS
{
    struct SPOT
    {
        VECTOR2I pos;
        double   dist = 0;      ///< nm from the centre
        bool     ring = false;  ///< between an exposed-pad IC's pads
    };

    std::vector<SPOT> spots;
    int               tested = 0;
};

VIA_SPOTS findViaSpots( BOARD* aBoard, kicadd::route::SESSION& aSession, const VECTOR2I& aCenter, int64_t aRadius,
                        BOARD_CONNECTED_ITEM* aNetItem, int aDiameter, int aDrill, int aLimit, int aBudget,
                        const std::function<bool( const VECTOR2I& )>& aWanted = nullptr )
{
    VIA_SPOTS found;
    const int net = aNetItem->GetNetCode();

    SHAPE_POLY_SET outline;
    const bool     haveOutline = aBoard->GetBoardPolygonOutlines( outline, false ) && outline.OutlineCount() > 0;
    const std::vector<BOX2I> bodies = icBodies( aBoard );

    BOX2I area( aCenter, VECTOR2I( 0, 0 ) );
    area.Inflate( (int) aRadius );

    // pads near the circle (any net): no spot on a pad or touching one of its own net
    std::vector<const PAD*> pads;

    for( FOOTPRINT* fp : aBoard->Footprints() )
    {
        if( !fp->GetBoundingBox( false ).Intersects( BOX2I( area ).Inflate( aDiameter ) ) )
            continue;

        for( const PAD* pad : fp->Pads() )
            pads.push_back( pad );
    }

    // a fine grid (a quarter via, 0.05..0.1 mm), tested nearest first until aLimit spots a via
    // apart are found or the budget is spent (the router check is the costly part)
    const double pitch = std::clamp( aDiameter / 4.0, 0.05e6, 0.1e6 );
    std::vector<std::pair<double, VECTOR2I>> grid;

    for( double y = area.GetTop(); y <= area.GetBottom(); y += pitch )
    {
        for( double x = area.GetLeft(); x <= area.GetRight(); x += pitch )
        {
            const VECTOR2I p( KiROUND( x ), KiROUND( y ) );
            const double   d = ( VECTOR2D( p ) - VECTOR2D( aCenter ) ).EuclideanNorm();

            if( d <= aRadius )
                grid.emplace_back( d, p );
        }
    }

    std::stable_sort( grid.begin(), grid.end(), []( const auto& a, const auto& b ) { return a.first < b.first; } );

    for( const auto& [d, p] : grid )
    {
        if( (int) found.spots.size() >= aLimit || found.tested >= aBudget )
            break;

        // near a chosen spot: no new spot can be taken there, skip the router check
        if( std::any_of( found.spots.begin(), found.spots.end(), [&]( const VIA_SPOTS::SPOT& q )
                         { return ( VECTOR2D( p ) - VECTOR2D( q.pos ) ).EuclideanNorm() < aDiameter; } ) )
            continue;

        if( ( haveOutline && !outline.Contains( p ) ) || ( aWanted && !aWanted( p ) ) )
            continue;

        // between an exposed-pad IC's pads (its pad ring, off the pads): allowed, the usual way in
        // for a fine-pitch QFN's power pins; said, as it sits under the part's body
        const bool ring = std::any_of( bodies.begin(), bodies.end(), [&]( const BOX2I& bb ) { return bb.Contains( p ); } );

        if( std::any_of( pads.begin(), pads.end(),
                         [&]( const PAD* pad )
                         {
                             return pad->GetNetCode() == net ? pad->HitTest( p, aDiameter / 2 )
                                                                           : pad->HitTest( p, 0 );
                         } ) )
            continue;

        found.tested++;

        if( aSession.ViaFits( p, aNetItem ) && aSession.ViaBlockers( p, net, aDiameter, aDrill ).empty() )
            found.spots.push_back( { p, d, ring } );
    }

    return found;
}


/// query_area via_net: findViaSpots for a net by name, with the via the router would use for it.
/// Returns an error text or nothing.
std::optional<std::string> viaSpots( BOARD* aBoard, const VECTOR2I& aCenter, int64_t aRadius,
                                     const std::string& aNet, int aLimit, QueryResponse& aOut )
{
    std::string         why;
    const NETINFO_ITEM* net = kicadd::FindNetLoose( *aBoard, aNet, &why );

    if( !net || net->GetNetCode() <= 0 )
        return why;

    BOARD_CONNECTED_ITEM* netItem = nullptr;

    for( FOOTPRINT* fp : aBoard->Footprints() )
    {
        for( PAD* pad : fp->Pads() )
        {
            if( pad->GetNetCode() == net->GetNetCode() && ( pad->GetLayerSet() & LSET::AllCuMask() ).any() )
            {
                netItem = pad;
                break;
            }
        }

        if( netItem )
            break;
    }

    if( !netItem )
    {
        for( PCB_TRACK* t : aBoard->Tracks() )
        {
            if( t->GetNetCode() == net->GetNetCode() )
            {
                netItem = t;
                break;
            }
        }
    }

    if( !netItem )
        return "net " + aNet + " has no pads or tracks";

    // the via the router would use for this net (its rules)
    const NETCLASS*                                nc = net->GetNetClass();
    const int via = nc && nc->HasViaDiameter() ? nc->GetViaDiameter()
                                               : aBoard->GetDesignSettings().GetCurrentViaSize();
    const int drill = nc && nc->HasViaDrill() ? nc->GetViaDrill() : aBoard->GetDesignSettings().GetCurrentViaDrill();
    aOut.set_via_diameter( via );
    aOut.set_via_drill( drill );

    kicadd::route::SESSION session( aBoard );
    const VIA_SPOTS        found = findViaSpots( aBoard, session, aCenter, aRadius, netItem, via, drill, aLimit, 40000 );

    for( const VIA_SPOTS::SPOT& s : found.spots )
    {
        setPoint( aOut.add_via_spots(), s.pos );
        aOut.add_via_dist( (int64_t) s.dist );
        aOut.add_via_in_ring( s.ring );
    }

    aOut.set_via_free( (int) found.spots.size() );
    aOut.set_via_tested( found.tested );
    return std::nullopt;
}


/// A route that failed at a via, before it is reported: what is in the via's way and the free
/// spots nearest to it. For the one result that is said, not for each spot a tool tries.
void explainVia( BOARD* aBoard, kicadd::route::SESSION& aSession, BOARD_CONNECTED_ITEM* aNetItem,
                 kicadd::route::RESULT& aRes, const std::function<bool( const VECTOR2I& )>& aWanted )
{
    if( aRes.ok || !aRes.viaAt || !aNetItem )
        return;

    aRes.viaBlockers = aSession.ViaBlockers( *aRes.viaAt, aNetItem->GetNetCode(), aRes.viaDiameter, aRes.viaDrill );

    // the via alone fits there: it is the track to it that does not (blockedBy says by what)
    if( aRes.viaBlockers.empty() )
        return;

    aRes.viaRadius = 3000000;

    for( const VIA_SPOTS::SPOT& s : findViaSpots( aBoard, aSession, *aRes.viaAt, aRes.viaRadius, aNetItem, aRes.viaDiameter,
                                                  aRes.viaDrill, 3, 6000, aWanted ).spots )
        aRes.viaFree.push_back( s.pos );
}

/// After auto_place on a board with tracks: the placed pads with the least room to an other-net
/// track or via on their layers, worst first; those with no room for one more track (width +
/// two clearances of the default class) counted. A measure of how wireable the spots are.
void tightPads( BOARD* aBoard, const std::vector<FOOTPRINT*>& aParts, AutoPlaceResponse& aOut )
{
    if( aBoard->Tracks().empty() || aParts.empty() )
        return;

    int width = aBoard->GetDesignSettings().GetCurrentTrackWidth(), gap = aBoard->GetDesignSettings().m_MinClearance;

    if( std::shared_ptr<NETCLASS> nc = aBoard->GetDesignSettings().m_NetSettings->GetDefaultNetclass() )
    {
        width = std::max( width, nc->GetTrackWidth() );
        gap = std::max( gap, nc->GetClearance() );
    }

    const int lane = width + 2 * gap;   // a track passes between the pad and it
    std::vector<std::pair<int, std::string>> rows;
    int                                      tight = 0;

    for( const FOOTPRINT* fp : aParts )
    {
        for( const PAD* pad : fp->Pads() )
        {
            if( pad->GetNetCode() <= 0 )
                continue;

            BOX2I reach = pad->GetBoundingBox();
            reach.Inflate( lane );
            int         best = INT_MAX;
            std::string what;

            for( const PCB_TRACK* t : aBoard->Tracks() )
            {
                if( t->GetNetCode() == pad->GetNetCode() || !t->GetBoundingBox().Intersects( reach ) )
                    continue;

                for( PCB_LAYER_ID layer : LSET( t->GetLayerSet() & pad->GetLayerSet() & LSET::AllCuMask() ).Seq() )
                {
                    int actual = 0;

                    if( pad->GetEffectiveShape( layer )->Collide( t->GetEffectiveShape( layer ).get(), lane, &actual )
                        && actual < best )
                    {
                        best = actual;
                        what = std::string( t->Type() == PCB_VIA_T ? "via " : "track " ) + t->GetNetname().ToStdString();
                    }
                }
            }

            if( best == INT_MAX )
                continue;

            tight += best < lane;
            char buf[48];
            std::snprintf( buf, sizeof( buf ), " %.2f mm to ", best / 1e6 );
            rows.emplace_back( best, fp->GetReference().ToStdString() + "." + pad->GetNumber().ToStdString() + buf + what );
        }
    }

    std::stable_sort( rows.begin(), rows.end(), []( const auto& a, const auto& b ) { return a.first < b.first; } );

    for( size_t i = 0; i < rows.size() && i < 5; ++i )
        aOut.add_tight_pads( rows[i].second );

    aOut.set_tight_count( tight );
}

} // namespace


HANDLER_RESULT<RouteResponse> KICADD_HANDLER_PCB::handleRouteShort( const HANDLER_CONTEXT<RouteShort>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    const RouteShort& req = aCtx.Request;

    if( req.refs().empty() && req.nets().empty() && !req.all() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "RouteShort needs refs, nets or all" ) );

    PCB_LAYER_ID layer = UNDEFINED_LAYER;

    if( !req.layer().empty() )
    {
        int id = b->GetLayerID( wxString::FromUTF8( req.layer() ) );

        if( id < 0 || !IsCopperLayer( id ) )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no copper layer " + req.layer() ) );

        layer = ToLAYER_ID( id );
    }

    RouteResponse            out;
    std::set<const FOOTPRINT*> parts;
    std::set<int>            nets;

    for( const std::string& ref : req.refs() )
    {
        FOOTPRINT* fp = b->FindFootprintByReference( wxString::FromUTF8( ref ) );

        if( !fp )
        {
            RouteResult* r = out.add_results();
            r->set_from( ref );
            r->set_error( "no such part" );
            continue;
        }

        parts.insert( fp );

        for( PAD* pad : fp->Pads() )
        {
            if( pad->GetNetCode() > 0 )
                nets.insert( pad->GetNetCode() );
        }
    }

    std::set<int> onlyNets;

    for( const std::string& name : req.nets() )
    {
        std::string   why;
        NETINFO_ITEM* net = kicadd::FindNetLoose( *b, name, &why );

        if( !net )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, why + " (board_summary lists the nets)" ) );

        onlyNets.insert( net->GetNetCode() );
    }

    if( parts.empty() )
        nets = onlyNets;

    // every net with something unrouted (the ones done are not worth a "skipped" line)
    if( req.all() && req.refs().empty() && req.nets().empty() )
    {
        for( NETINFO_ITEM* net : b->GetNetInfo() )
        {
            RN_NET* rn = net->GetNetCode() > 0 ? b->GetConnectivity()->GetRatsnestForNet( net->GetNetCode() ) : nullptr;

            if( rn && !rn->GetEdges().empty() )
                nets.insert( net->GetNetCode() );
        }
    }

    // A net with a copper pour is joined by it: tracks between its pads (GND pulled as lines
    // between every part) are what the pour should do. Left out unless the net is named or
    // include_poured; skip_nets covers the ones still to be poured
    {
        std::map<int, std::set<wxString>> poured;

        for( ZONE* z : b->Zones() )
        {
            if( !z->GetIsRuleArea() && z->GetNetCode() > 0 && z->IsOnCopperLayer() )
            {
                for( PCB_LAYER_ID l : z->GetLayerSet().CuStack() )
                    poured[z->GetNetCode()].insert( LSET::Name( l ) );
            }
        }

        for( auto it = nets.begin(); it != nets.end(); )
        {
            NETINFO_ITEM* ni = b->FindNet( *it );
            wxString      name = ni ? ni->GetNetname() : wxString();
            bool          skip = false;

            for( const std::string& g : req.skip_nets() )
            {
                if( name.Matches( wxString::FromUTF8( g ) ) )
                {
                    out.add_skipped_nets( name.ToStdString( wxConvUTF8 ) );
                    skip = true;
                    break;
                }
            }

            if( !skip && !req.include_poured() && !onlyNets.count( *it ) && poured.count( *it ) )
            {
                wxString layers;

                for( const wxString& l : poured[*it] )
                    layers += ( layers.IsEmpty() ? wxString() : wxString( wxS( ", " ) ) ) + l;

                out.add_skipped_poured( ( name + wxS( " (" ) + layers + wxS( ")" ) ).ToStdString( wxConvUTF8 ) );
                skip = true;
            }

            it = skip ? nets.erase( it ) : std::next( it );
        }
    }

    struct CONN
    {
        BOARD_CONNECTED_ITEM* a;
        BOARD_CONNECTED_ITEM* z;
        VECTOR2I              pa, pz;
        long long             length;
    };

    std::vector<CONN>                  conns;
    std::shared_ptr<CONNECTIVITY_DATA> conn = b->GetConnectivity();
    std::optional<std::vector<BOX2I>>  bodies;   // made when a via is first needed

    for( int code : nets )
    {
        if( !onlyNets.empty() && !onlyNets.count( code ) )
            continue;

        RN_NET* rn = conn->GetRatsnestForNet( code );

        if( !rn )
            continue;

        for( const CN_EDGE& edge : rn->GetEdges() )
        {
            std::shared_ptr<const CN_ANCHOR> a = edge.GetSourceNode(), z = edge.GetTargetNode();

            if( !a || !z || a->Dirty() || z->Dirty() || !a->Parent() || !z->Parent() )
                continue;

            if( !parts.empty() && !parts.count( a->Parent()->GetParentFootprint() )
                && !parts.count( z->Parent()->GetParentFootprint() ) )
                continue;

            if( a->Parent()->Type() == PCB_ZONE_T || z->Parent()->Type() == PCB_ZONE_T )
                continue;

            CONN c{ a->Parent(), z->Parent(), entry( a->Parent(), a->Pos() ), entry( z->Parent(), z->Pos() ), 0 };
            c.length = ( c.pz - c.pa ).EuclideanNorm();

            if( req.max_length() > 0 && c.length > req.max_length() )
                continue;

            // start from the pad of the parts asked for, or from a pad rather than a track
            if( ( !parts.empty() && !parts.count( c.a->GetParentFootprint() ) )
                || ( c.a->Type() != PCB_PAD_T && c.z->Type() == PCB_PAD_T ) )
            {
                std::swap( c.a, c.z );
                std::swap( c.pa, c.pz );
            }

            conns.push_back( c );
        }
    }

    // shortest first: a short connection has the fewest ways round, a long one the most
    std::stable_sort( conns.begin(), conns.end(), []( const CONN& x, const CONN& y ) { return x.length < y.length; } );

    constexpr size_t MAX_ROUTES = 300;

    if( conns.size() > MAX_ROUTES )
        conns.resize( MAX_ROUTES );

    // The via search (dozens of router walks per failed connection) has a time budget, so a
    // dense board answers within the client's timeout; the connections after it are said
    // (KICADD_ROUTE_SHORT_S: another budget, for autoplace_bench.py, whose rates must not hang on the
    // machine's load)
    const char*  budgetEnv = std::getenv( "KICADD_ROUTE_SHORT_S" );
    const double budget = budgetEnv && std::atof( budgetEnv ) > 0 ? std::atof( budgetEnv ) : 45.0;
    const auto   t0 = std::chrono::steady_clock::now();
    auto         overBudget = [&]()
    {
        return std::chrono::duration<double>( std::chrono::steady_clock::now() - t0 ).count() > budget;
    };

    kicadd::route::SESSION session( b );
    int                    routed = 0;

    // a fine-pitch pad at either end: necked there when its class's width does not fit
    auto routeNecked = [&]( const kicadd::route::REQUEST& aReq )
    {
        kicadd::route::REQUEST q = aReq;
        std::string            cls;
        const std::string      n = applyNecks( b, q, true, &cls );
        kicadd::route::RESULT  a = session.Route( q );

        if( a.ok && !n.empty() )
        {
            a.neck = n;
            a.widthFrom = cls.empty() ? "netclass" : cls;
        }

        return a;
    };

    for( const CONN& c : conns )
    {
        kicadd::route::REQUEST r;
        r.fromItem = c.a;
        r.from = c.pa;
        r.toItem = c.z;
        r.to = c.pz;

        // the layer asked for; else as route chooses, and for through-hole at both ends F.Cu
        // first, then B.Cu
        auto layersFor = [&]( const BOARD_CONNECTED_ITEM* aEnd ) -> std::vector<PCB_LAYER_ID>
        {
            if( layer == UNDEFINED_LAYER && throughAll( c.a ) && throughAll( aEnd ) )
                return { F_Cu, B_Cu };

            return { layer };
        };

        kicadd::route::RESULT res;
        BOARD_CONNECTED_ITEM* zItem = c.z;
        VECTOR2I              zPos = c.pz;

        auto attempt = [&]( BOARD_CONNECTED_ITEM* aEnd, const VECTOR2I& aPos )
        {
            r.toItem = aEnd;
            r.to = aPos;

            for( PCB_LAYER_ID l : layersFor( aEnd ) )
            {
                r.layer = l;
                kicadd::route::RESULT a = routeNecked( r );

                if( a.ok || res.error.empty() )
                    res = a;

                if( a.ok )
                {
                    zItem = aEnd;
                    zPos = aPos;
                    return true;
                }
            }

            return false;
        };

        // Not to the nearest copper of the other side (a track on the far layer, say): the
        // other pads and vias it is joined to, nearest first, may be reachable on another layer
        bool done = attempt( c.z, c.pz );

        if( !done )
        {
            for( BOARD_CONNECTED_ITEM* alt : alternatives( *conn, c.z, c.a, c.pa ) )
            {
                if( attempt( alt, alt->GetPosition() ) )
                {
                    done = true;
                    break;
                }
            }
        }

        // Still not: with vias. Ends on different layers (a part on each side): one via on the
        // way; on the same layer: over the other side and back (two vias). The spots along the
        // straight line, middle first, and beside it
        if( !done && !req.no_vias() && b->GetCopperLayerCount() >= 2 && overBudget() )
        {
            res.error += " (vias not tried: this call's 45 s for the via search was spent; route_short these again, "
                         "fewer at a time)";
        }
        else if( !done && !req.no_vias() && b->GetCopperLayerCount() >= 2 )
        {
            auto sideOf = [&]( const BOARD_CONNECTED_ITEM* aItem, PCB_LAYER_ID aOther ) -> PCB_LAYER_ID
            {
                if( throughAll( aItem ) )
                    return aOther != UNDEFINED_LAYER ? aOther : F_Cu;

                if( aItem->Type() == PCB_PAD_T )
                    return aItem->IsOnLayer( F_Cu ) ? F_Cu : aItem->IsOnLayer( B_Cu ) ? B_Cu : aItem->GetLayer();

                return aItem->GetLayer();
            };

            PCB_LAYER_ID lz = sideOf( c.z, UNDEFINED_LAYER );
            PCB_LAYER_ID la = sideOf( c.a, lz );

            if( throughAll( c.z ) )
                lz = la;

            const PCB_LAYER_ID other = la == F_Cu ? B_Cu : F_Cu;
            const VECTOR2D     d = VECTOR2D( c.pz - c.pa );
            const double       len = d.EuclideanNorm();
            const VECTOR2D     across = len > 0 ? VECTOR2D( -d.y / len, d.x / len ) : VECTOR2D( 0, 1 );

            auto spot = [&]( double aT, double aOff )
            {
                return VECTOR2I( VECTOR2D( c.pa ) + d * aT + across * aOff );
            };

            const double offsets[] = { 0, 0.8e6, -0.8e6, 1.6e6, -1.6e6 };
            kicadd::route::RESULT firstFail = res;
            int                   tries = 0, underIc = 0;

            if( !bodies )
                bodies = req.allow_under_ic() ? std::vector<BOX2I>() : icBodies( b );

            auto tryStops = [&]( const std::vector<kicadd::route::STOP>& aStops )
            {
                if( overBudget() )
                    return false;

                // a via under a QFN's body lands on its thermal pad or between it and the pads
                for( const kicadd::route::STOP& st : aStops )
                {
                    for( const BOX2I& body : *bodies )
                    {
                        if( body.Contains( st.pos ) )
                        {
                            underIc++;
                            return false;
                        }
                    }
                }

                r.toItem = c.z;
                r.to = c.pz;
                r.layer = la;
                r.stops = aStops;
                tries++;
                kicadd::route::RESULT a = routeNecked( r );
                r.stops.clear();

                if( a.ok )
                {
                    res = a;
                    zItem = c.z;
                    zPos = c.pz;
                    return true;
                }

                return false;
            };

            if( la != lz )
            {
                for( double t : { 0.5, 0.3, 0.7, 0.15, 0.85 } )
                {
                    for( double off : offsets )
                    {
                        if( !done && tryStops( { { spot( t, off ), lz, false } } ) )
                            done = true;
                    }
                }
            }
            else
            {
                for( double off1 : offsets )
                {
                    for( double off2 : offsets )
                    {
                        if( !done && std::fabs( off1 - off2 ) < 1e5
                            && tryStops( { { spot( 0.15, off1 ), other, false }, { spot( 0.85, off2 ), lz, false } } ) )
                            done = true;
                    }
                }

                for( double off1 : offsets )
                {
                    for( double off2 : offsets )
                    {
                        if( !done && std::fabs( off1 - off2 ) >= 1e5
                            && tryStops( { { spot( 0.15, off1 ), other, false }, { spot( 0.85, off2 ), lz, false } } ) )
                            done = true;
                    }
                }
            }

            // Off the straight line: free via spots on a grid around both ends (a detour round a
            // part, a gap between two others), the shortest way through them first. Spots
            // spread out (one per 0.8 mm), so a blocked area costs one try, not ten.
            int detourTries = 0;

            if( !done && len > 0 && !overBudget() )
            {
                SHAPE_POLY_SET outline;
                const bool     haveOutline = b->GetBoardPolygonOutlines( outline, false ) && outline.OutlineCount() > 0;
                BOX2I          area( c.pa, VECTOR2I( 0, 0 ) );
                area.Merge( c.pz );
                area.Inflate( (int) std::max( 1.5e6, 0.4 * len ) );

                if( haveOutline )
                    area = area.Intersect( outline.BBox() );

                const double pitch = std::max( 0.25e6, std::sqrt( (double) area.GetWidth() * area.GetHeight() / 4000.0 ) );
                std::vector<VECTOR2I> free;

                for( double y = area.GetTop(); y <= area.GetBottom(); y += pitch )
                {
                    for( double x = area.GetLeft(); x <= area.GetRight(); x += pitch )
                    {
                        VECTOR2I p( (int) x, (int) y );

                        if( haveOutline && !outline.Contains( p ) )
                            continue;

                        if( std::any_of( bodies->begin(), bodies->end(), [&]( const BOX2I& bb ) { return bb.Contains( p ); } ) )
                            continue;

                        // not on the ends themselves: a via on its own pad would pass the test
                        // (same net) but is a via-in-pad, and on the pad's centre no route at all
                        if( ( VECTOR2D( p ) - VECTOR2D( c.pa ) ).EuclideanNorm() < 0.6e6
                            || ( VECTOR2D( p ) - VECTOR2D( c.pz ) ).EuclideanNorm() < 0.6e6
                            || c.a->HitTest( p, 0 ) || c.z->HitTest( p, 0 ) )
                            continue;

                        if( session.ViaFits( p, c.a ) )
                            free.push_back( p );
                    }
                }

                auto dist = []( const VECTOR2I& u, const VECTOR2I& v ) { return ( VECTOR2D( u ) - VECTOR2D( v ) ).EuclideanNorm(); };

                // the best few by aCost, at least 0.8 mm apart
                auto pick = [&]( auto aCost, size_t aCount )
                {
                    std::vector<VECTOR2I> sorted = free, chosen;
                    std::stable_sort( sorted.begin(), sorted.end(),
                                      [&]( const VECTOR2I& u, const VECTOR2I& v ) { return aCost( u ) < aCost( v ); } );

                    for( const VECTOR2I& p : sorted )
                    {
                        if( chosen.size() >= aCount )
                            break;

                        if( std::none_of( chosen.begin(), chosen.end(), [&]( const VECTOR2I& q ) { return dist( p, q ) < 0.8e6; } ) )
                            chosen.push_back( p );
                    }

                    return chosen;
                };

                constexpr int MAX_DETOURS = 16;

                if( la != lz )
                {
                    for( const VECTOR2I& v : pick( [&]( const VECTOR2I& p ) { return dist( c.pa, p ) + dist( p, c.pz ); },
                                                   MAX_DETOURS ) )
                    {
                        detourTries++;

                        if( tryStops( { { v, lz, false } } ) )
                        {
                            done = true;
                            break;
                        }
                    }
                }
                else
                {
                    // down near one end, back up near the other
                    std::vector<VECTOR2I> nearA = pick( [&]( const VECTOR2I& p ) { return dist( c.pa, p ) + 0.3 * dist( p, c.pz ); }, 5 );
                    std::vector<VECTOR2I> nearZ = pick( [&]( const VECTOR2I& p ) { return dist( c.pz, p ) + 0.3 * dist( p, c.pa ); }, 5 );
                    std::vector<std::pair<VECTOR2I, VECTOR2I>> pairs;

                    for( const VECTOR2I& v1 : nearA )
                    {
                        for( const VECTOR2I& v2 : nearZ )
                        {
                            if( dist( v1, v2 ) >= 0.8e6 )
                                pairs.emplace_back( v1, v2 );
                        }
                    }

                    std::stable_sort( pairs.begin(), pairs.end(),
                                      [&]( const auto& x, const auto& y )
                                      {
                                          return dist( c.pa, x.first ) + dist( x.first, x.second ) + dist( x.second, c.pz )
                                                 < dist( c.pa, y.first ) + dist( y.first, y.second ) + dist( y.second, c.pz );
                                      } );

                    for( size_t i = 0; i < pairs.size() && i < (size_t) MAX_DETOURS && !done; ++i )
                    {
                        detourTries++;

                        if( tryStops( { { pairs[i].first, other, false }, { pairs[i].second, lz, false } } ) )
                            done = true;
                    }
                }
            }

            if( !done )
            {
                res = firstFail;
                res.error += " (and with vias: " + std::to_string( tries ) + " spot(s) tried along the way and round it, none fits"
                             + ( underIc ? "; " + std::to_string( underIc )
                                                   + " under an exposed-pad IC's body left out: allow_under_ic=true tries them"
                                         : std::string() )
                             + ")";
            }
        }

        explainVia( b, session, c.a, res );

        RouteResult* rr = out.add_results();
        rr->set_from( endName( c.a, c.pa ) );
        rr->set_to( endName( zItem, zPos ) );
        fillResult( *rr, res );
        routed += res.ok ? 1 : 0;
    }

    out.set_dry_run( req.dry_run() );

    if( req.dry_run() || routed == 0 )
    {
        fillUnconnected( out, unconnectedNow( b, m_deferMinPads ) );
        return out;
    }

    commitRoutes( session.TakeAdded(), session.Replaced(), "route " + std::to_string( routed ) + " connection(s)", out );
    return out;
}


HANDLER_RESULT<AddTracksResponse> KICADD_HANDLER_PCB::handleAddTracks( const HANDLER_CONTEXT<AddTracks>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    const AddTracks&             req = aCtx.Request;
    const BOARD_DESIGN_SETTINGS& bds = b->GetDesignSettings();
    AddTracksResponse            out;

    if( !bds.m_DRCEngine )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "the board's design rules are not loaded" ) );

    // --- the items, every one that cannot be made named (all, not the first)
    std::vector<NETINFO_ITEM*> nets;
    std::vector<PCB_LAYER_ID>  layers;
    std::vector<std::string>   netErrors( req.nets_size() );

    for( int i = 0; i < req.nets_size(); ++i )
    {
        NETINFO_ITEM* net = kicadd::FindNetLoose( *b, req.nets( i ), &netErrors[i] );
        nets.push_back( net && net->GetNetCode() > 0 ? net : nullptr );

        if( !nets.back() && netErrors[i].empty() )
            netErrors[i] = "no net " + req.nets( i );
    }

    for( const std::string& name : req.layers() )
    {
        const int id = b->GetLayerID( wxString::FromUTF8( name ) );
        layers.push_back( id >= 0 && IsCopperLayer( id ) && b->IsLayerEnabled( ToLAYER_ID( id ) ) ? ToLAYER_ID( id )
                                                                                                 : UNDEFINED_LAYER );
    }

    std::vector<std::unique_ptr<PCB_TRACK>> made;
    std::vector<std::pair<bool, int>>       source;   // made[i]: a via?, its index in the request
    constexpr int64_t                       FURTHEST = 1000000000;   // 1 m: past it a unit mistake

    auto bad = [&]( bool aVia, int aIndex, const std::string& aWhy )
    {
        out.add_bad( std::string( aVia ? "vias[" : "tracks[" ) + std::to_string( aIndex ) + "]: " + aWhy );
    };

    auto netFor = [&]( bool aVia, int aIndex, int aNet ) -> NETINFO_ITEM*
    {
        if( aNet < 0 || aNet >= (int) nets.size() )
            bad( aVia, aIndex, "no net given" );
        else if( !nets[aNet] )
            bad( aVia, aIndex, netErrors[aNet] );
        else
            return nets[aNet];

        return nullptr;
    };

    for( int i = 0; i < req.tracks_size(); ++i )
    {
        const NewTrack& t = req.tracks( i );
        NETINFO_ITEM*   net = netFor( false, i, t.net() );
        const bool      layerOk = t.layer() >= 0 && t.layer() < (int) layers.size() && layers[t.layer()] != UNDEFINED_LAYER;

        if( !layerOk )
            bad( false, i, "no copper layer " + ( t.layer() >= 0 && t.layer() < req.layers_size() ? req.layers( t.layer() )
                                                                                                  : std::string( "given" ) ) );

        std::vector<VECTOR2I> points;
        bool                  inside = true;

        for( int k = 0; k + 1 < t.xy_size(); k += 2 )
        {
            inside = inside && std::llabs( t.xy( k ) ) <= FURTHEST && std::llabs( t.xy( k + 1 ) ) <= FURTHEST;
            points.emplace_back( (int) std::clamp( (int64_t) t.xy( k ), -FURTHEST, FURTHEST ),
                                 (int) std::clamp( (int64_t) t.xy( k + 1 ), -FURTHEST, FURTHEST ) );
        }

        if( !inside )
            bad( false, i, "a point over 1 m from the origin (points are in mm)" );
        else if( t.arc() ? points.size() != 3 : points.size() < 2 )
            bad( false, i, t.arc() ? "an arc needs start, mid and end" : "two points or more" );
        else if( std::adjacent_find( points.begin(), points.end() ) != points.end() )
            bad( false, i, "two points in a row are the same (@" + ptText( *std::adjacent_find( points.begin(), points.end() ) ) + ")" );

        if( !net || !layerOk || !inside || points.size() < 2 )
            continue;

        const NETCLASS* nc = net->GetNetClass();
        const int width = t.width() > 0 ? t.width() : nc && nc->HasTrackWidth() ? nc->GetTrackWidth() : bds.GetCurrentTrackWidth();

        auto keep = [&]( PCB_TRACK* aTrack )
        {
            aTrack->SetWidth( width );
            aTrack->SetLayer( layers[t.layer()] );
            aTrack->SetNet( net );
            made.emplace_back( aTrack );
            source.emplace_back( false, i );
        };

        if( t.arc() && points.size() == 3 )
        {
            SHAPE_ARC arc( points[0], points[1], points[2], 0 );
            keep( new PCB_ARC( b, &arc ) );
        }
        else
        {
            for( size_t k = 1; k < points.size(); ++k )
            {
                PCB_TRACK* seg = new PCB_TRACK( b );
                seg->SetStart( points[k - 1] );
                seg->SetEnd( points[k] );
                keep( seg );
            }
        }
    }

    out.set_segments( (int) made.size() );

    for( int i = 0; i < req.vias_size(); ++i )
    {
        const NewVia& v = req.vias( i );
        NETINFO_ITEM* net = netFor( true, i, v.net() );

        if( std::llabs( v.x() ) > FURTHEST || std::llabs( v.y() ) > FURTHEST )
        {
            bad( true, i, "over 1 m from the origin (at is in mm)" );
            continue;
        }

        if( !net )
            continue;

        const NETCLASS* nc = net->GetNetClass();
        const int dia = v.diameter() > 0 ? v.diameter() : nc && nc->HasViaDiameter() ? nc->GetViaDiameter() : bds.GetCurrentViaSize();
        const int drill = v.drill() > 0 ? v.drill() : nc && nc->HasViaDrill() ? nc->GetViaDrill() : bds.GetCurrentViaDrill();

        if( drill >= dia )
        {
            bad( true, i, "drill " + mmText( drill ) + " is not smaller than the diameter " + mmText( dia ) );
            continue;
        }

        PCB_VIA* via = new PCB_VIA( b );
        via->SetPosition( VECTOR2I( (int) v.x(), (int) v.y() ) );
        via->SetWidth( PADSTACK::TEMP_ALL_LAYERS, dia );
        via->SetDrill( drill );
        via->SetNet( net );
        via->SetViaType( VIATYPE::THROUGH );   // before SetLayerPair
        via->SetLayerPair( F_Cu, B_Cu );
        made.emplace_back( via );
        source.emplace_back( true, i );
        out.set_vias( out.vias() + 1 );
    }

    if( !out.bad().empty() )
        return out;

    if( made.empty() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no tracks and no vias given" ) );

    // --- replace: the tracks of these nets go in the same edit; until then nothing is touched
    std::vector<PCB_TRACK*>               goes;
    std::unordered_set<const BOARD_ITEM*> gone;
    std::map<int, NetTracks>              perNet;

    for( const std::unique_ptr<PCB_TRACK>& t : made )
    {
        NetTracks& n = perNet[t->GetNetCode()];
        n.set_net( t->GetNetname().ToStdString( wxConvUTF8 ) );
        n.set_added( n.added() + 1 );
    }

    if( req.replace() )
    {
        for( PCB_TRACK* t : b->Tracks() )
        {
            auto it = perNet.find( t->GetNetCode() );

            if( it == perNet.end() )
                continue;

            if( t->IsLocked() )
            {
                out.set_locked_kept( out.locked_kept() + 1 );
                continue;
            }

            goes.push_back( t );
            gone.insert( t );
            it->second.set_removed( it->second.removed() + 1 );
        }

        for( const auto& [code, n] : perNet )
            *out.add_replaced() = n;
    }

    // --- the rules, the whole batch
    std::vector<PCB_TRACK*> fresh;

    for( const std::unique_ptr<PCB_TRACK>& t : made )
        fresh.push_back( t.get() );

    {
        kicadd::NEW_TRACK_CHECK check( b, fresh, gone );
        std::set<std::tuple<int, bool, int, std::string>> said;   // one per item given, kind and other
        std::map<int, std::pair<bool, std::optional<VECTOR2I>>> spots;

        for( kicadd::NEW_TRACK_CHECK::VIOLATION& v : check.Run() )
        {
            const auto [aVia, aIndex] = source[v.a];
            const auto other = v.b >= 0 ? source[v.b] : std::pair( false, -1 );

            // the segments of one polyline against the same thing: its worst (they come first)
            if( !said.emplace( (int) v.drc.type() * 2 + aVia, other.first, aIndex,
                               v.b >= 0 ? std::to_string( other.second ) : v.drc.b_id() + v.drc.b() )
                         .second )
                continue;

            AddTracksViolation* a = out.add_violations();
            *a->mutable_drc() = v.drc;
            a->set_a_via( aVia );
            a->set_a( aIndex );

            if( v.b >= 0 )
            {
                a->set_b_new( true );
                a->set_b_via( other.first );
                a->set_b( other.second );
            }

            // where the via would do: for the first 10 vias at fault
            if( aVia && v.drc.type() != DT_VIA_SIZE && ( spots.count( v.a ) || spots.size() < 10 ) )
            {
                if( !spots.count( v.a ) )
                    spots[v.a] = { true, check.FreeSpot( v.a, 3000000 ) };

                a->set_searched( true );

                if( const std::optional<VECTOR2I>& p = spots[v.a].second )
                {
                    a->mutable_free()->set_x( p->x );
                    a->mutable_free()->set_y( p->y );
                }
            }
        }
    }

    out.mutable_edit()->set_dry_run( req.dry_run() );

    if( req.dry_run() || ( !out.violations().empty() && !req.force() ) )
    {
        fillUnconnected( *out.mutable_edit(), unconnectedNow( b, m_deferMinPads ) );
        return out;
    }

    commitRoutes( std::move( made ), goes,
                  ( req.replace() ? "replace tracks of " + std::to_string( perNet.size() ) + " net(s): " : std::string() )
                          + "add " + std::to_string( out.segments() ) + " track(s), " + std::to_string( out.vias() ) + " via(s)",
                  *out.mutable_edit() );
    out.set_written( true );
    return out;
}


HANDLER_RESULT<FanoutResponse> KICADD_HANDLER_PCB::handleFanout( const HANDLER_CONTEXT<Fanout>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    const Fanout& req = aCtx.Request;

    if( req.nets().empty() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "Fanout needs nets (e.g. GND)" ) );

    PCB_LAYER_ID onlyLayer = UNDEFINED_LAYER;

    if( !req.layer().empty() )
    {
        int id = b->GetLayerID( wxString::FromUTF8( req.layer() ) );

        if( id < 0 || !IsCopperLayer( id ) )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no copper layer " + req.layer() ) );

        onlyLayer = ToLAYER_ID( id );
    }

    FanoutResponse out;
    RouteResponse& routes = *out.mutable_routes();
    std::set<int>  nets;

    for( const std::string& name : req.nets() )
    {
        std::string why;

        if( NETINFO_ITEM* net = kicadd::FindNetLoose( *b, name, &why ) )
            nets.insert( net->GetNetCode() );
        else
            out.add_no_zone( why );
    }

    std::vector<FOOTPRINT*> parts;

    if( req.refs().empty() )
    {
        parts.assign( b->Footprints().begin(), b->Footprints().end() );
    }
    else
    {
        for( const std::string& ref : req.refs() )
        {
            if( FOOTPRINT* fp = b->FindFootprintByReference( wxString::FromUTF8( ref ) ) )
                parts.push_back( fp );
            else
                out.add_no_zone( ref + " (no such part)" );
        }
    }

    std::shared_ptr<CONNECTIVITY_DATA> conn = b->GetConnectivity();
    kicadd::route::SESSION             session( b );
    std::map<std::string, std::vector<std::string>> noZone;   ///< "VCC" -> the pads left alone
    int                                routed = 0;
    int                                explained = 0;   ///< failed vias looked into (explainVia)

    static const VECTOR2D dirs[8] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 },
                                      { M_SQRT1_2, M_SQRT1_2 }, { -M_SQRT1_2, M_SQRT1_2 },
                                      { M_SQRT1_2, -M_SQRT1_2 }, { -M_SQRT1_2, -M_SQRT1_2 } };

    for( FOOTPRINT* fp : parts )
    {
        for( PAD* pad : fp->Pads() )
        {
            if( !nets.count( pad->GetNetCode() ) )
                continue;

            if( throughAll( pad ) )
            {
                out.set_skipped_tht( out.skipped_tht() + 1 );
                continue;
            }

            PCB_LAYER_ID padLayer = LSET( pad->GetLayerSet() & LSET::AllCuMask() ).Seq().front();

            // the zones of the net on another layer (or the layer asked for)
            std::vector<std::pair<ZONE*, PCB_LAYER_ID>> zones;

            for( ZONE* z : b->Zones() )
            {
                if( z->GetIsRuleArea() || z->GetNetCode() != pad->GetNetCode() )
                    continue;

                for( PCB_LAYER_ID l : LSET( z->GetLayerSet() & LSET::AllCuMask() ).Seq() )
                {
                    if( l != padLayer && ( onlyLayer == UNDEFINED_LAYER || l == onlyLayer ) )
                        zones.emplace_back( z, l );
                }
            }

            if( zones.empty() )
            {
                noZone[pad->GetNetname().ToStdString()
                       + ( onlyLayer != UNDEFINED_LAYER ? " on " + LSET::Name( onlyLayer ).ToStdString() : "" )]
                        .push_back( endName( pad, pad->GetPosition() ) );
                continue;
            }

            // already joined to such a zone (its fill, a via, a track), and to the rest of the
            // net: a pad in an island of the pour cut off from the rest still has a ratsnest line
            bool done = false;

            for( BOARD_CONNECTED_ITEM* item : conn->GetConnectedItems( pad ) )
            {
                for( auto& [z, l] : zones )
                    done = done || item == z;
            }

            if( done )
            {
                if( RN_NET* rn = conn->GetRatsnestForNet( pad->GetNetCode() ) )
                {
                    for( const CN_EDGE& e : rn->GetEdges() )
                    {
                        if( ( e.GetSourceNode() && e.GetSourceNode()->Parent() == pad )
                            || ( e.GetTargetNode() && e.GetTargetNode()->Parent() == pad ) )
                            done = false;
                    }
                }
            }

            if( done )
            {
                out.set_skipped_done( out.skipped_done() + 1 );
                continue;
            }

            // the nearest layer first (a through via reaches all of them; the nearest is the
            // shortest way down)
            auto layerDist = [&]( PCB_LAYER_ID aLayer )
            {
                return std::abs( (int) CopperLayerToOrdinal( aLayer ) - (int) CopperLayerToOrdinal( padLayer ) );
            };

            std::stable_sort( zones.begin(), zones.end(),
                              [&]( const auto& x, const auto& y ) { return layerDist( x.second ) < layerDist( y.second ); } );

            // inside the copper of one of them (its fill; the outline while it is unfilled)
            auto zoneAt = [&]( const VECTOR2I& aPos ) -> std::optional<PCB_LAYER_ID>
            {
                for( auto& [z, l] : zones )
                {
                    bool inside = z->IsFilled() && z->HasFilledPolysForLayer( l )
                                          ? z->GetFilledPolysList( l )->Contains( aPos )
                                          : z->Outline()->Contains( aPos );

                    if( inside )
                        return l;
                }

                return std::nullopt;
            };

            PCB_LAYER_ID target = zones.front().second;

            // a via next to the pad: outwards from the part first, nearer first
            const NETCLASS* cls = pad->GetEffectiveNetClass();
            const int       viaR = ( cls && cls->HasViaDiameter() ? cls->GetViaDiameter()
                                                                    : b->GetDesignSettings().GetCurrentViaSize() ) / 2;
            const int       clr = cls && cls->HasClearance() ? cls->GetClearance() : b->GetDesignSettings().m_MinClearance;
            const BOX2I     box = pad->GetBoundingBox();
            VECTOR2D        out0 = VECTOR2D( pad->GetPosition() - fp->GetPosition() );

            std::vector<VECTOR2D> order( std::begin( dirs ), std::end( dirs ) );
            std::stable_sort( order.begin(), order.end(),
                              [&]( const VECTOR2D& x, const VECTOR2D& y ) { return x.Dot( out0 ) > y.Dot( out0 ); } );

            kicadd::route::RESULT res, first;
            bool                  found = false;

            for( int step = 0; step < 7 && !found; ++step )
            {
                for( const VECTOR2D& d : order )
                {
                    double   reach = std::abs( d.x ) * box.GetWidth() / 2.0 + std::abs( d.y ) * box.GetHeight() / 2.0;
                    double   dist = reach + viaR + clr + step * 250000.0;
                    VECTOR2I at = pad->GetPosition() + VECTOR2I( KiROUND( d.x * dist ), KiROUND( d.y * dist ) );

                    std::optional<PCB_LAYER_ID> here = zoneAt( at );

                    if( !here )
                        continue;

                    kicadd::route::REQUEST r;
                    r.fromItem = pad;
                    r.from = pad->GetPosition();
                    r.to = at;
                    r.layer = padLayer;
                    r.endViaTo = *here;
                    std::string cls;
                    const std::string n = applyNecks( b, r, false, &cls );
                    res = session.Route( r );

                    if( res.ok && !n.empty() )
                    {
                        res.neck = n;
                        res.widthFrom = cls;
                    }

                    if( first.error.empty() && !first.ok )
                        first = res;

                    if( res.ok && res.drc.empty() )
                    {
                        found = true;
                        target = *here;
                        break;
                    }
                }
            }

            RouteResult* rr = routes.add_results();
            rr->set_from( endName( pad, pad->GetPosition() ) );
            rr->set_to( "via to " + LSET::Name( target ).ToStdString() );

            if( found )
            {
                fillResult( *rr, res );
                routed++;
            }
            else
            {
                // the free spots for the first 20 pads: a search each
                if( explained++ < 20 )
                    explainVia( b, session, pad, first, [&]( const VECTOR2I& aPos ) { return zoneAt( aPos ).has_value(); } );

                fillResult( *rr, first );
                rr->set_net( pad->GetNetname().ToStdString() );
                rr->set_ok( false );
                rr->set_error( first.error.empty() ? "no spot near the pad inside the copper of a " + pad->GetNetname().ToStdString()
                                                             + " zone on another layer"
                               : first.viaAt ? "no room for a via near the pad (the first spot tried: " + ptText( *first.viaAt )
                                                       + "; a smaller via: set_rules)"
                                             : "no room for a via near the pad (" + first.error + ")" );
            }
        }
    }

    for( const auto& [n, pads] : noZone )
    {
        std::string list;

        for( size_t i = 0; i < pads.size() && i < 8; ++i )
            list += ( i ? ", " : "" ) + pads[i];

        if( pads.size() > 8 )
            list += " +" + std::to_string( pads.size() - 8 ) + " more";

        out.add_no_zone( n + ": " + list );
    }

    routes.set_dry_run( req.dry_run() );

    if( req.dry_run() || routed == 0 )
    {
        fillUnconnected( routes, unconnectedNow( b, m_deferMinPads ) );
        return out;
    }

    commitRoutes( session.TakeAdded(), session.Replaced(), "fan out " + std::to_string( routed ) + " pad(s)", routes );
    return out;
}


HANDLER_RESULT<FixThermalsResponse> KICADD_HANDLER_PCB::handleFixThermals( const HANDLER_CONTEXT<FixThermals>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    using kicadd::thermals::STARVED;

    const FixThermals&          req = aCtx.Request;
    FixThermalsResponse         out;
    const std::vector<STARVED>  pads = kicadd::thermals::Find( b );
    std::string                 label = req.merge();
    bool                        joins = !label.empty();

    out.set_ignored( b->GetDesignSettings().GetSeverity( DRCE_STARVED_THERMAL ) == RPT_SEVERITY_IGNORE );

    // the net's filled copper on the other layers
    auto pourAt = [&]( const STARVED& aPad, const VECTOR2I& aPos ) -> PCB_LAYER_ID
    {
        for( ZONE* z : b->Zones() )
        {
            if( z->GetIsRuleArea() || z->IsTeardropArea() || z->GetNetCode() != aPad.pad->GetNetCode() )
                continue;

            for( PCB_LAYER_ID l : LSET( z->GetLayerSet() & LSET::AllCuMask() ).Seq() )
            {
                if( l != aPad.layer && z->HasFilledPolysForLayer( l ) && z->GetFilledPolysList( l )->Contains( aPos ) )
                    return l;
            }
        }

        return UNDEFINED_LAYER;
    };

    // a via the pad's tracks lead to, already in such a pour
    auto viaOf = [&]( const STARVED& aPad ) -> PCB_VIA*
    {
        std::shared_ptr<CONNECTIVITY_DATA> conn = b->GetConnectivity();
        std::vector<BOARD_CONNECTED_ITEM*> queue = { aPad.pad };
        std::set<BOARD_CONNECTED_ITEM*>    seen = { aPad.pad };

        for( size_t i = 0; i < queue.size() && i < 50; ++i )
        {
            for( PCB_TRACK* t : conn->GetConnectedTracks( queue[i] ) )
            {
                if( !seen.insert( t ).second )
                    continue;

                if( t->Type() != PCB_VIA_T )
                    queue.push_back( t );
                else if( pourAt( aPad, t->GetPosition() ) != UNDEFINED_LAYER )
                    return static_cast<PCB_VIA*>( t );
            }
        }

        return nullptr;
    };

    for( const STARVED& s : pads )
    {
        StarvedPad* p = out.add_pads();
        p->set_pad( endName( s.pad, s.pad->GetPosition() ) );
        p->set_net( s.pad->GetNetname().ToStdString( wxConvUTF8 ) );
        p->set_layer( LSET::Name( s.layer ).ToStdString() );
        p->set_spokes( s.spokes );
        p->set_wanted( s.wanted );

        if( PCB_VIA* via = throughAll( s.pad ) ? nullptr : viaOf( s ) )
        {
            p->set_via_to( LSET::Name( pourAt( s, via->GetPosition() ) ).ToStdString() );
            setPoint( p->mutable_via_at(), via->GetPosition() );
        }
    }

    // one undo step, however many commits it takes (the rounds before too)
    auto commit = [&]( std::vector<std::unique_ptr<PCB_TRACK>>&& aItems )
    {
        const bool join = joins && !m_undo.empty() && m_undo.back().label == label;
        RouteResponse edit;
        commitRoutes( std::move( aItems ), {}, "fix starved thermals", edit );

        if( join && m_undo.size() >= 2 )
        {
            HISTORY_ENTRY last = std::move( m_undo.back() );
            m_undo.pop_back();
            std::vector<TRACK_SNAPSHOT>& all = m_undo.back().tracksAdded;
            all.insert( all.end(), std::make_move_iterator( last.tracksAdded.begin() ), std::make_move_iterator( last.tracksAdded.end() ) );
        }

        joins = true;
        label = edit.history_label();
        edit.set_tracks_added( edit.tracks_added() + out.edit().tracks_added() );
        edit.set_vias_added( edit.vias_added() + out.edit().vias_added() );
        *out.mutable_edit() = std::move( edit );
    };

    if( req.fix() && !pads.empty() )
    {
        // --- short tracks to the same pour
        kicadd::thermals::PLAN                  plan = kicadd::thermals::PlanTracks( b, pads );
        std::vector<std::unique_ptr<PCB_TRACK>> tracks;
        bool                                    left = false;

        for( size_t i = 0; i < pads.size(); ++i )
        {
            StarvedPad* p = out.mutable_pads( (int) i );
            p->set_tracks( (int) plan.tracks[i].size() );

            if( plan.tracks[i].empty() )
                p->set_why( plan.why[i] );

            for( std::unique_ptr<PCB_TRACK>& t : plan.tracks[i] )
                tracks.push_back( std::move( t ) );

            // a through-hole pad is in every layer's pour itself; a via the pad has is enough
            left = left || ( !p->tracks() && !throughAll( pads[i].pad ) && p->via_to().empty() );
        }

        if( !tracks.empty() )
            commit( std::move( tracks ) );

        // --- a via beside the rest (the router's world with those tracks in it). In the pad's own
        // pour too it counts as a spoke; elsewhere it is copper DRC does not count
        if( left )
        {
            kicadd::route::SESSION session( b );
            constexpr int64_t      RADIUS = 3000000;
            int                    vias = 0;

            for( size_t i = 0; i < pads.size(); ++i )
            {
                const STARVED& s = pads[i];
                StarvedPad*    p = out.mutable_pads( (int) i );

                // the same pad in two pours: one via does
                for( size_t k = 0; k < i && p->via_to().empty(); ++k )
                {
                    if( pads[k].pad == s.pad && out.pads( (int) k ).via() )
                    {
                        p->set_via_to( out.pads( (int) k ).via_to() );
                        *p->mutable_via_at() = out.pads( (int) k ).via_at();
                    }
                }

                if( p->tracks() || throughAll( s.pad ) || !p->via_to().empty() )
                    continue;

                const NETCLASS* nc = s.pad->GetEffectiveNetClass();
                const int       dia = nc && nc->HasViaDiameter() ? nc->GetViaDiameter() : b->GetDesignSettings().GetCurrentViaSize();
                const int       drill = nc && nc->HasViaDrill() ? nc->GetViaDrill() : b->GetDesignSettings().GetCurrentViaDrill();
                const VECTOR2I  at = s.pad->ShapePos( s.layer );

                auto wanted = [&]( const VECTOR2I& aPos ) { return pourAt( s, aPos ) != UNDEFINED_LAYER; };
                bool        any = false;
                std::string cut;   // the other net's pour a track or via there would part

                for( const VIA_SPOTS::SPOT& spot : findViaSpots( b, session, at, RADIUS, s.pad, dia, drill, 8, 6000, wanted ).spots )
                {
                    any = true;

                    kicadd::route::REQUEST r;
                    r.fromItem = s.pad;
                    r.from = at;
                    r.to = spot.pos;
                    r.layer = s.layer;
                    r.endViaTo = pourAt( s, spot.pos );
                    r.strict = true;
                    r.refuse = [&]( const PCB_TRACK* aTrack )
                    {
                        const std::string pour = kicadd::thermals::OtherPourInWay( b, aTrack );

                        if( !pour.empty() )
                            cut = pour;

                        return pour;
                    };
                    applyNecks( b, r, false );
                    const kicadd::route::RESULT res = session.Route( r );

                    if( res.ok && res.drc.empty() )
                    {
                        p->set_via( true );
                        p->set_via_to( LSET::Name( r.endViaTo ).ToStdString() );
                        setPoint( p->mutable_via_at(), spot.pos );
                        p->clear_why();
                        ++vias;
                        break;
                    }
                }

                if( !p->via() )
                    p->set_why( p->why() + ( !cut.empty() ? "; a via within 3 mm would cut " + cut
                                             : any ? std::string( "; no way for a track to a via within 3 mm" )
                                                   : std::string( "; no free spot for a via into the net's pour on another layer within 3 mm" ) ) );
            }

            if( vias )
                commit( session.TakeAdded() );
        }
    }

    if( out.edit().history_label().empty() )
        fillUnconnected( *out.mutable_edit(), unconnectedNow( b, m_deferMinPads ) );

    return out;
}


HANDLER_RESULT<StitchViasResponse> KICADD_HANDLER_PCB::handleStitchVias( const HANDLER_CONTEXT<StitchVias>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    const StitchVias& req = aCtx.Request;
    const wxString    netName = req.net().empty() ? wxString( wxS( "GND" ) ) : wxString::FromUTF8( req.net() );
    std::string       why;
    NETINFO_ITEM*     net = kicadd::FindNetLoose( *b, netName, &why );

    if( !net || net->GetNetCode() <= 0 )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, why ) );

    const int              code = net->GetNetCode();
    BOARD_DESIGN_SETTINGS& bds = b->GetDesignSettings();
    const NETCLASS*        nc = net->GetNetClass();
    const int dia = nc && nc->HasViaDiameter() ? nc->GetViaDiameter() : bds.GetCurrentViaSize();
    const int drill = nc && nc->HasViaDrill() ? nc->GetViaDrill() : bds.GetCurrentViaDrill();
    const int clr = std::max( nc && nc->HasClearance() ? nc->GetClearance() : 0, bds.m_MinClearance );
    const int r = dia / 2;

    StitchViasResponse out;
    out.set_via_diameter( dia );
    out.set_via_drill( drill );
    out.set_dry_run( req.dry_run() );

    // --- vias where asked: no pour needed, no grid; each said with what of the net it touches
    if( !req.at().empty() )
    {
        kicadd::route::SESSION session( b );
        int                    placed = 0;
        int                    explained = 0;   // failed ones looked into (explainVia)

        // something of the net the router knows, for the free spots near a point that does not do
        BOARD_CONNECTED_ITEM* ofNet = nullptr;

        for( PCB_TRACK* t : b->Tracks() )
        {
            if( !ofNet && t->GetNetCode() == code )
                ofNet = t;
        }

        for( FOOTPRINT* fp : b->Footprints() )
        {
            for( PAD* pad : fp->Pads() )
            {
                if( !ofNet && pad->GetNetCode() == code && pad->IsOnCopperLayer() )
                    ofNet = pad;
            }
        }

        // in a pour of the net: the free spots are in it too
        auto inPour = [&]( const VECTOR2I& aPos )
        {
            return std::any_of( b->Zones().begin(), b->Zones().end(), [&]( const ZONE* z )
                                { return !z->GetIsRuleArea() && z->GetNetCode() == code && z->Outline()->Contains( aPos ); } );
        };

        for( const Point& pt : req.at() )
        {
            const VECTOR2I p( (int) pt.x(), (int) pt.y() );
            char           at[64];
            std::snprintf( at, sizeof( at ), "@%g,%g", std::round( pcbIUScale.IUTomm( p.x ) * 1000 ) / 1000,
                           std::round( pcbIUScale.IUTomm( p.y ) * 1000 ) / 1000 );

            kicadd::route::RESULT res = session.PlaceVia( p, code, dia, drill );

            if( !res.ok )
            {
                // said as route says it: what is in its way, where it would do (the first 20: a search each)
                if( explained++ < 20 )
                    explainVia( b, session, ofNet, res, inPour( p ) ? std::function<bool( const VECTOR2I& )>( inPour ) : nullptr );

                if( !res.viaBlockers.empty() )
                {
                    res.error = "no room";
                    fillResult( ( *out.mutable_at_failed() )[out.at_results_size()], res );
                }

                out.add_at_results( std::string( at ) + ": not placed: " + res.error );
                continue;
            }

            placed++;
            std::vector<std::string> joins;

            for( ZONE* z : b->Zones() )
            {
                if( !z->GetIsRuleArea() && z->GetNetCode() == code && z->Outline()->Contains( p ) )
                {
                    for( PCB_LAYER_ID l : LSET( z->GetLayerSet() & LSET::AllCuMask() ).Seq() )
                        joins.push_back( "zone " + LSET::Name( l ).ToStdString() );
                }
            }

            for( PCB_TRACK* t : b->Tracks() )
            {
                if( t->GetNetCode() == code && t->HitTest( p, r ) )
                {
                    joins.push_back( t->Type() == PCB_VIA_T ? "via" : "track " + LSET::Name( t->GetLayer() ).ToStdString() );
                    break;
                }
            }

            for( FOOTPRINT* fp : b->Footprints() )
            {
                for( PAD* pad : fp->Pads() )
                {
                    if( pad->GetNetCode() == code && pad->HitTest( p, r ) )
                        joins.push_back( "pad " + fp->GetReference().ToStdString() + "." + pad->GetNumber().ToStdString() );
                }
            }

            std::string j;

            for( const std::string& x : joins )
                j += ( j.empty() ? "" : ", " ) + x;

            out.add_at_results( std::string( at ) + ( j.empty() ? ": touches nothing of the net yet (route a track to it)"
                                                                 : ": on " + j ) );
        }

        out.set_vias_added( placed );

        if( req.dry_run() || placed == 0 )
        {
            fillUnconnected( out, unconnectedNow( b, m_deferMinPads ) );
            return out;
        }

        RouteResponse routes;
        commitRoutes( session.TakeAdded(), {}, "add " + std::to_string( placed ) + " " + netName.ToStdString() + " via(s)",
                      routes );
        out.set_history_label( routes.history_label() );
        out.set_unconnected( routes.unconnected() );
        *out.mutable_ratsnest_pending() = routes.ratsnest_pending();
        *out.mutable_large_included() = routes.large_included();
        return out;
    }

    // --- the net's copper, layer by layer: its zones' fills; `inner` keeps a via's radius from their edge
    std::map<PCB_LAYER_ID, SHAPE_POLY_SET> copper, inner;
    int                                    unfilled = 0;

    for( ZONE* z : b->Zones() )
    {
        if( z->GetIsRuleArea() || z->IsTeardropArea() || z->GetNetCode() != code )
            continue;

        for( PCB_LAYER_ID l : LSET( z->GetLayerSet() & LSET::AllCuMask() ).Seq() )
        {
            if( z->IsFilled() && z->HasFilledPolysForLayer( l ) && z->GetFilledPolysList( l )->OutlineCount() )
                copper[l].Append( *z->GetFilledPolysList( l ) );
            else
                unfilled++;
        }
    }

    for( auto& [l, poly] : copper )
    {
        poly.Simplify();
        poly.BuildBBoxCaches();
        inner[l] = poly.CloneDropTriangulation();
        inner[l].Deflate( r, CORNER_STRATEGY::ROUND_ALL_CORNERS, bds.m_MaxError );
        inner[l].BuildBBoxCaches();
        out.add_layers( LSET::Name( l ).ToStdString() );
    }

    // poured on one layer only (an inner +3V3 plane): a via there joins that plane to what
    // reaches it on the other layers (a track, a pad's stub), so only where asked (area)
    const bool areaGiven = req.has_area_min() && req.has_area_max();
    const bool oneLayer = copper.size() == 1 && !unfilled;

    if( oneLayer && !areaGiven )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                netName.ToStdString() + " has filled copper only on " + LSET::Name( copper.begin()->first ).ToStdString()
                + ": a via in it joins nothing else. Give area [x0, y0, x1, y1] where its tracks or pads will reach "
                  "the vias (an inner plane; or route {from: pad, to: \"zone\"}: a pad's own via into it), or pour "
                  "another layer (zones create {\"net\": \"" + netName.ToStdString() + "\"} pours F.Cu and B.Cu)" ) );

    if( oneLayer )
        out.add_notes( netName.ToStdString() + " is poured on " + LSET::Name( copper.begin()->first ).ToStdString()
                       + " only: the vias join it to the net's tracks / pads that reach them (route to them)" );

    if( copper.size() < 2 && !oneLayer )
    {
        std::string have;

        for( auto& [l, poly] : copper )
            have += LSET::Name( l ).ToStdString();

        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                "stitching vias join " + netName.ToStdString() + "'s copper on two layers or more; it has filled copper "
                + ( have.empty() ? std::string( "on no layer" ) : "only on " + have )
                + ( unfilled ? " (refill_zones first)" : " (zones create {\"net\": \"" + netName.ToStdString()
                                                                + "\"} pours F.Cu and B.Cu)" ) ) );
    }

    if( unfilled )
        out.add_notes( std::to_string( unfilled ) + " zone layer(s) of " + netName.ToStdString()
                       + " not filled: refill_zones first, or they are left out" );

    auto layersAt = [&]( const VECTOR2I& aP )
    {
        int n = 0;

        for( auto& [l, poly] : inner )
            n += poly.Contains( aP ) ? 1 : 0;

        return n;
    };

    // --- what a via may not sit on: pads (any net), tracks (any net), courtyards, rule areas
    //     with no vias. Bucketed by a 2 mm grid, each item in the cells its box touches.
    const int                                              CELL = pcbIUScale.mmToIU( 2 );
    std::unordered_map<int64_t, std::vector<BOARD_ITEM*>>  cells;
    auto key = []( int64_t cx, int64_t cy ) { return ( cx << 32 ) ^ ( cy & 0xffffffff ); };
    auto bucket = [&]( BOARD_ITEM* aItem, BOX2I aBox )
    {
        aBox.Inflate( r + clr );

        for( int64_t cx = aBox.GetX() / CELL - 1; cx <= aBox.GetRight() / CELL; ++cx )
        {
            for( int64_t cy = aBox.GetY() / CELL - 1; cy <= aBox.GetBottom() / CELL; ++cy )
                cells[key( cx, cy )].push_back( aItem );
        }
    };

    std::vector<VECTOR2I> netHoles;   // vias and through-holes of the net: a stitching via near one is not needed

    for( FOOTPRINT* fp : b->Footprints() )
    {
        if( !req.under_parts() )
            bucket( fp, fp->GetBoundingBox( false ) );

        for( PAD* pad : fp->Pads() )
        {
            bucket( pad, pad->GetBoundingBox() );

            if( pad->GetNetCode() == code && pad->HasHole() )
                netHoles.push_back( pad->GetPosition() );
        }
    }

    for( PCB_TRACK* t : b->Tracks() )
    {
        bucket( t, t->GetBoundingBox() );

        if( t->Type() == PCB_VIA_T && t->GetNetCode() == code )
            netHoles.push_back( t->GetPosition() );
    }

    for( ZONE* z : b->Zones() )
    {
        if( z->GetIsRuleArea() && z->GetDoNotAllowVias() )
            bucket( z, z->GetBoundingBox() );
    }

    auto blockedAt = [&]( const VECTOR2I& aP ) -> bool
    {
        auto it = cells.find( key( aP.x / CELL - ( aP.x < 0 ? 1 : 0 ), aP.y / CELL - ( aP.y < 0 ? 1 : 0 ) ) );

        if( it == cells.end() )
            return false;

        const SHAPE_CIRCLE via( aP, r );

        for( BOARD_ITEM* item : it->second )
        {
            switch( item->Type() )
            {
            case PCB_FOOTPRINT_T:
            {
                FOOTPRINT* fp = static_cast<FOOTPRINT*>( item );
                const SHAPE_POLY_SET& crt = fp->GetCourtyard( fp->IsFlipped() ? B_CrtYd : F_CrtYd );

                if( crt.OutlineCount() ? crt.Contains( aP ) : fp->GetBoundingBox( false ).Contains( aP ) )
                    return true;

                break;
            }

            case PCB_PAD_T:
            {
                PAD* pad = static_cast<PAD*>( item );

                for( PCB_LAYER_ID l : LSET( pad->GetLayerSet() & LSET::AllCuMask() ).Seq() )
                {
                    std::shared_ptr<SHAPE> shape = pad->GetEffectiveShape( l );

                    if( shape && shape->Collide( &via, clr ) )
                        return true;
                }

                if( std::shared_ptr<SHAPE_SEGMENT> hole = pad->GetEffectiveHoleShape() )
                {
                    if( hole->Collide( &via, std::max( clr, bds.m_HoleToHoleMin ) ) )
                        return true;
                }

                break;
            }

            case PCB_TRACE_T:
            case PCB_ARC_T:
            case PCB_VIA_T:
            {
                PCB_TRACK* t = static_cast<PCB_TRACK*>( item );
                std::shared_ptr<SHAPE> shape = t->GetEffectiveShape( t->Type() == PCB_VIA_T ? F_Cu : t->GetLayer() );

                if( shape && shape->Collide( &via, clr ) )
                    return true;

                break;
            }

            case PCB_ZONE_T:
                if( static_cast<ZONE*>( item )->Outline()->Collide( aP, r ) )
                    return true;

                break;

            default:
                break;
            }
        }

        return false;
    };

    const int64_t spacing = req.spacing() > 0 ? std::max<int64_t>( req.spacing(), dia + clr ) : pcbIUScale.mmToIU( 5 );
    const int     maxVias = req.max() > 0 ? req.max() : 500;
    const int64_t nearest = spacing / 2;

    auto nearHole = [&]( const VECTOR2I& aP, int64_t aDist )
    {
        for( const VECTOR2I& h : netHoles )
        {
            if( ( h - aP ).SquaredEuclideanNorm() < aDist * aDist )
                return true;
        }

        return false;
    };

    BOX2I area;

    if( req.has_area_min() && req.has_area_max() )
    {
        VECTOR2I a( req.area_min().x(), req.area_min().y() ), c( req.area_max().x(), req.area_max().y() );
        area = BOX2I( a, c - a );
        area.Normalize();
    }
    else
    {
        bool first = true;

        for( auto& [l, poly] : copper )
        {
            if( first )
                area = poly.BBox();
            else
                area.Merge( poly.BBox() );

            first = false;
        }
    }

    kicadd::route::SESSION session( b );
    int                    placed = 0;

    auto tryAt = [&]( const VECTOR2I& aP ) -> bool
    {
        if( blockedAt( aP ) )
            return false;

        kicadd::route::RESULT res = session.PlaceVia( aP, code, dia, drill );

        if( !res.ok )
            return false;

        netHoles.push_back( aP );
        placed++;
        return true;
    };

    // --- the grid (absolute: multiples of the spacing)
    for( int64_t y = ( area.GetY() + spacing - 1 ) / spacing * spacing; y <= area.GetBottom() && placed < maxVias; y += spacing )
    {
        for( int64_t x = ( area.GetX() + spacing - 1 ) / spacing * spacing; x <= area.GetRight() && placed < maxVias; x += spacing )
        {
            VECTOR2I p( (int) x, (int) y );
            out.set_grid_points( out.grid_points() + 1 );

            if( layersAt( p ) < ( oneLayer ? 1 : 2 ) )
                continue;

            out.set_in_copper( out.in_copper() + 1 );

            if( nearHole( p, nearest ) )
                out.set_near_existing( out.near_existing() + 1 );
            else if( !tryAt( p ) )
                out.set_blocked( out.blocked() + 1 );
        }
    }

    // --- islands: copper of the net with no via or through-hole of it in it
    if( !req.no_islands() && !oneLayer )
    {
        const double minArea = std::pow( pcbIUScale.mmToIU( 2 ), 2 );   // 4 mm²: room for a via
        std::vector<std::string> left;
        std::vector<VECTOR2I>    open;   // the ends of the net's unrouted connections

        // (brings the ratsnest up to date first: a refill leaves it for later)
        b->GetConnectivity()->RunOnUnconnectedEdges(
                [&]( CN_EDGE& aEdge )
                {
                    for( const std::shared_ptr<const CN_ANCHOR>& end : { aEdge.GetSourceNode(), aEdge.GetTargetNode() } )
                    {
                        if( end && end->Parent() && end->Parent()->GetNetCode() == code )
                            open.push_back( end->Pos() );
                    }

                    return true;
                } );

        // (inside the outline: a pad with thermal spokes sits in a hole of the fill)
        auto unjoined = [&]( const SHAPE_LINE_CHAIN& aOutline )
        {
            return std::any_of( open.begin(), open.end(), [&]( const VECTOR2I& p ) { return aOutline.PointInside( p, 1000 ); } );
        };

        for( auto& [l, poly] : copper )
        {
            for( int i = 0; i < poly.OutlineCount() && placed < maxVias; ++i )
            {
                if( area.GetWidth() > 0 && !area.Intersects( poly.COutline( i ).BBox() ) )
                    continue;

                bool has = false;

                for( const VECTOR2I& h : netHoles )
                {
                    if( poly.Contains( h, i ) )
                    {
                        has = true;
                        break;
                    }
                }

                if( has )
                    continue;

                SHAPE_POLY_SET island;
                island.AddPolygon( poly.CPolygon( i ) );
                const double a = island.Area();

                // Small ones as well when the ratsnest ends in them: they are what DRC calls
                // unconnected afterwards (the rest hang on a track or a pad already joined)
                const bool tiny = a < minArea;

                if( tiny && !unjoined( poly.COutline( i ) ) )
                    continue;

                // the free points of the island, nearest its middle first
                const BOX2I    box = island.BBox();
                const int      step = tiny ? std::max( dia / 4, (int) pcbIUScale.mmToIU( 0.1 ) )
                                            : std::max( dia, (int) pcbIUScale.mmToIU( 0.5 ) );
                const VECTOR2I mid = box.Centre();
                std::vector<VECTOR2I> pts;

                for( int y = box.GetY() + step / 2; y < box.GetBottom(); y += step )
                {
                    for( int x = box.GetX() + step / 2; x < box.GetRight(); x += step )
                    {
                        VECTOR2I p( x, y );

                        if( inner[l].Contains( p ) && poly.Contains( p, i ) )
                            pts.push_back( p );
                    }
                }

                std::sort( pts.begin(), pts.end(), [&]( const VECTOR2I& p, const VECTOR2I& q )
                           { return ( p - mid ).SquaredEuclideanNorm() < ( q - mid ).SquaredEuclideanNorm(); } );

                bool joined = false;

                for( size_t k = 0; k < pts.size() && k < 400 && !joined; ++k )
                {
                    if( layersAt( pts[k] ) >= 2 && tryAt( pts[k] ) )
                        joined = true;
                }

                if( joined )
                {
                    out.set_islands_joined( out.islands_joined() + 1 );
                }
                else
                {
                    char buf[160];
                    std::snprintf( buf, sizeof( buf ), "%s @%.2f,%.2f (%.1f mm²%s)", LSET::Name( l ).ToStdString().c_str(),
                                   pcbIUScale.IUTomm( mid.x ), pcbIUScale.IUTomm( mid.y ), a / 1e12,
                                   tiny ? ", unconnected: small for a via, a track joins it" : "" );
                    left.push_back( buf );
                }
            }
        }

        for( size_t k = 0; k < left.size() && k < 10; ++k )
            out.add_islands_left( left[k] );

        if( left.size() > 10 )
            out.add_islands_left( "+" + std::to_string( left.size() - 10 ) + " more" );
    }

    if( placed >= maxVias )
        out.add_notes( "stopped at max=" + std::to_string( maxVias ) + " vias" );

    out.set_vias_added( placed );
    std::shared_ptr<CONNECTIVITY_DATA> conn = b->GetConnectivity();

    if( req.dry_run() || placed == 0 )
    {
        fillUnconnected( out, unconnectedNow( b, m_deferMinPads ) );
        return out;
    }

    RouteResponse routes;
    commitRoutes( session.TakeAdded(), {}, "stitch " + std::to_string( placed ) + " " + netName.ToStdString() + " via(s)",
                  routes );
    out.set_history_label( routes.history_label() );
    out.set_unconnected( routes.unconnected() );
    *out.mutable_ratsnest_pending() = routes.ratsnest_pending();
    *out.mutable_large_included() = routes.large_included();
    return out;
}


HANDLER_RESULT<TeardropsResponse> KICADD_HANDLER_PCB::handleTeardrops( const HANDLER_CONTEXT<Teardrops>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    const Teardrops&  req = aCtx.Request;
    const bool        on = !req.remove();
    TeardropsResponse out;
    std::set<int>     nets;
    std::set<const FOOTPRINT*> parts;

    for( const std::string& n : req.nets() )
    {
        std::string   why;
        NETINFO_ITEM* net = kicadd::FindNetLoose( *b, n, &why );

        if( net && net->GetNetCode() > 0 )
            nets.insert( net->GetNetCode() );
        else
            out.add_missing( why );
    }

    for( const std::string& ref : req.refs() )
    {
        if( FOOTPRINT* fp = b->FindFootprintByReference( wxString::FromUTF8( ref ) ) )
            parts.insert( fp );
        else
            out.add_missing( ref );
    }

    if( ( !req.nets().empty() && nets.empty() ) || ( !req.refs().empty() && parts.empty() ) )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "not found: none of the nets / parts given" ) );

    std::vector<BOARD_CONNECTED_ITEM*> todo;
    int                                already = 0;

    auto consider = [&]( BOARD_CONNECTED_ITEM* aItem )
    {
        if( aItem->GetNetCode() <= 0 || ( !nets.empty() && !nets.count( aItem->GetNetCode() ) ) )
            return;

        if( aItem->GetTeardropParams().m_Enabled == on )
            already++;
        else
            todo.push_back( aItem );
    };

    for( FOOTPRINT* fp : b->Footprints() )
    {
        if( !parts.empty() && !parts.count( fp ) )
            continue;

        for( PAD* pad : fp->Pads() )
        {
            const bool pth = pad->GetAttribute() == PAD_ATTRIB::PTH;
            const bool smd = pad->GetAttribute() == PAD_ATTRIB::SMD;

            if( ( pth && !req.no_pth() ) || ( smd && req.smd() ) )
                consider( pad );
        }
    }

    if( !req.no_vias() && ( parts.empty() || !nets.empty() ) )
    {
        for( PCB_TRACK* t : b->Tracks() )
        {
            if( t->Type() == PCB_VIA_T )
                consider( t );
        }
    }

    auto count = [&]()
    {
        int n = 0;

        for( ZONE* z : b->Zones() )
            n += z->IsTeardropArea() ? 1 : 0;

        return n;
    };

    out.set_before( count() );
    out.set_already( already );
    out.set_changed( (int) todo.size() );
    out.set_dry_run( req.dry_run() );

    if( req.dry_run() || todo.empty() )
    {
        out.set_after( out.before() );
        return out;
    }

    HISTORY_ENTRY entry;
    entry.label = std::string( on ? "teardrops on " : "teardrops off " ) + std::to_string( todo.size() ) + " pad(s) / via(s)";
    MoveResponse moved;

    runCommit(
            [&]( BOARD_COMMIT& aCommit )
            {
                for( BOARD_CONNECTED_ITEM* item : todo )
                {
                    aCommit.Modify( item );
                    item->SetTeardropsEnabled( on );
                    entry.teardropFlags.push_back( { item->m_Uuid, !on, on } );
                }

                return std::vector<KIID>();
            },
            wxString::FromUTF8( "Agent: " + entry.label ), moved );

    out.set_after( count() );
    out.set_history_label( entry.label );
    record( std::move( entry ) );
    return out;
}


void KICADD_HANDLER_PCB::commitRoutes( std::vector<std::unique_ptr<PCB_TRACK>>&& aAdded,
                                       const std::vector<PCB_TRACK*>& aReplaced, const std::string& aLabel,
                                       RouteResponse& aOut )
{
    BOARD* b = board();

    if( aAdded.empty() && aReplaced.empty() )
        return;

    HISTORY_ENTRY entry;
    entry.label = aLabel;
    MoveResponse moved;
    int          tracks = 0, vias = 0;

    for( const std::unique_ptr<PCB_TRACK>& t : aAdded )
        ( t->Type() == PCB_VIA_T ? vias : tracks )++;

    std::vector<PCB_TRACK*> onBoard;

    runCommit(
            [&]( BOARD_COMMIT& aCommit )
            {
                for( PCB_TRACK* t : aReplaced )
                {
                    entry.tracksRemoved.push_back( { nullptr, t->GetNetCode() > 0 ? t->GetNetname() : wxString() } );
                    aCommit.Remove( t );
                }

                for( std::unique_ptr<PCB_TRACK>& t : aAdded )
                {
                    PCB_TRACK* raw = t.release();
                    onBoard.push_back( raw );
                    aCommit.Add( raw );
                }

                return std::vector<KIID>();
            },
            wxString::FromUTF8( "Agent: " + aLabel ), moved );

    // the history's own copies: undo removes the board's by id, redo adds copies back
    for( PCB_TRACK* t : onBoard )
    {
        PCB_TRACK* copy = static_cast<PCB_TRACK*>( t->Clone() );
        copy->SetNet( NETINFO_LIST::OrphanedItem() );
        copy->SetParent( nullptr );
        entry.tracksAdded.push_back( { std::shared_ptr<PCB_TRACK>( copy ), t->GetNetCode() > 0 ? t->GetNetname() : wxString() } );
    }

    for( size_t i = 0; i < aReplaced.size(); ++i )
    {
        PCB_TRACK* t = editorOwnsUndo() ? static_cast<PCB_TRACK*>( aReplaced[i]->Clone() ) : aReplaced[i];
        t->SetNet( NETINFO_LIST::OrphanedItem() );
        t->SetParent( nullptr );
        entry.tracksRemoved[i].track.reset( t );
    }

    aOut.set_unconnected( moved.unconnected() );
    *aOut.mutable_ratsnest_pending() = moved.ratsnest_pending();
    *aOut.mutable_large_included() = moved.large_included();
    aOut.set_tracks_added( tracks );
    aOut.set_vias_added( vias );
    aOut.set_history_label( entry.label );
    record( std::move( entry ) );
}


HANDLER_RESULT<MoveResponse>
KICADD_HANDLER_PCB::handleAddFootprint( const HANDLER_CONTEXT<AddFootprint>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    const AddFootprint&        req = aCtx.Request;
    std::unique_ptr<FOOTPRINT> fp;
    std::string                source;
    const FOOTPRINT*           like = nullptr;

    if( !req.lcsc().empty() )
    {
        kicadd::lcsc::PART  part;
        kicadd::lcsc::SAVED saved;
        std::string         err;

        if( !kicadd::lcsc::FetchPart( req.lcsc(), false, part, err, true, !req.keep_silk() ) )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, err ) );

        source = "LCSC " + part.lcsc + " (" + part.title + "; JLCEDA/EasyEDA Official Library";

        if( kicadd::lcsc::SaveToProjectLibrary( b, part, saved, err ) )
        {
            source += ", saved as " + saved.libId + ( saved.registered ? ", LCSC library added to fp-lib-table" : "" );

            // the symbol too, so the schematic side finds the part later (best effort)
            kicadd::lcsc::SAVED_SYMBOL sym;

            if( kicadd::lcsc::SaveSymbolToProjectLibrary( b, m_context->GetKiway(), part, sym, err ) )
                source += ", symbol " + sym.libId;
        }
        else
            source += ", not saved: " + err;

        source += ")";

        if( !part.note.empty() )
            source += "; " + part.note;

        if( saved.kept )
            source += "; " + saved.note;
        else if( std::string silk = kicadd::lcsc::SilkNote( part ); !silk.empty() )
            source += "; " + silk;

        fp.reset( static_cast<FOOTPRINT*>( part.footprint->Duplicate( IGNORE_PARENT_GROUP ) ) );
        fp->SetFPID( part.footprint->GetFPID() );
        BOARD_DESIGN_SETTINGS& bds = b->GetDesignSettings();
        fp->ApplyDefaultSettings( *b, bds.m_StyleFPFields, bds.m_StyleFPText, bds.m_StyleFPShapes,
                                  bds.m_StyleFPDimensions, bds.m_StyleFPBarcodes );
    }
    else if( !req.like().empty() )
    {
        like = b->FindFootprintByReference( wxString::FromUTF8( req.like() ) );

        if( !like )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no footprint " + req.like() ) );

        fp = copyAsNew( like );
        source = "copy of " + req.like() + " (" + like->GetFPID().Format().wx_str().ToStdString() + ")";
    }
    else if( !req.lib_id().empty() )
    {
        LIB_ID libId;

        if( libId.Parse( wxString::FromUTF8( req.lib_id() ) ) >= 0 || libId.GetLibNickname().empty()
            || libId.GetLibItemName().empty() )
        {
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                              "lib_id must be Nickname:Name, got " + req.lib_id() ) );
        }

        if( FOOTPRINT* loaded = loadFromTable( b, libId ) )
        {
            fp.reset( loaded );
            source = "library table";
        }
        else if( ( fp = loadFromDirectories( b, libId, source ) ) )
        {
            fp->ClearAllNets();
            BOARD_DESIGN_SETTINGS& bds = b->GetDesignSettings();
            fp->ApplyDefaultSettings( *b, bds.m_StyleFPFields, bds.m_StyleFPText, bds.m_StyleFPShapes,
                                      bds.m_StyleFPDimensions, bds.m_StyleFPBarcodes );
        }
        else
        {
            for( const FOOTPRINT* candidate : b->Footprints() )
            {
                if( candidate->GetFPID() == libId )
                {
                    fp = copyAsNew( candidate );
                    source = "copy of " + candidate->GetReference().ToStdString() + " (no library has it)";
                    break;
                }
            }
        }

        if( !fp )
        {
            std::string where = "the library table";

            for( const wxString& dir : footprintDirectories() )
                where += ", " + dir.ToStdString();

            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                              "footprint " + req.lib_id() + " not found (searched " + where
                                                      + " and the board)" ) );
        }

        fp->SetFPID( libId );
    }
    else
    {
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "AddFootprint needs lib_id, lcsc or like" ) );
    }

    // Reference designator.
    wxString ref = wxString::FromUTF8( req.ref() );

    if( ref.IsEmpty() )
    {
        if( !like )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                              "AddFootprint needs ref (e.g. \"R?\" for the next free R)" ) );

        ref = referencePrefix( like->GetReference() ) + wxS( "?" );
    }

    if( ref.EndsWith( wxS( "?" ) ) )
        ref = nextReference( b, ref.Left( ref.length() - 1 ) );

    if( b->FindFootprintByReference( ref ) )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, ref.ToStdString() + " already exists" ) );

    // Pad numbers must exist; report the valid ones otherwise.
    std::set<wxString> numbers;

    for( const PAD* pad : fp->Pads() )
        numbers.insert( pad->GetNumber() );

    for( const auto& [number, net] : req.nets() )
    {
        if( !numbers.count( wxString::FromUTF8( number ) ) )
        {
            std::string valid;

            for( const wxString& n : numbers )
                valid += ( valid.empty() ? "" : "," ) + n.ToStdString();

            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                              "no pad " + number + " on " + req.lib_id() + req.like() + req.lcsc()
                                                      + " (pads: " + valid + ")" ) );
        }
    }

    fp->SetReference( ref );

    if( !req.value().empty() )
        fp->SetValue( wxString::FromUTF8( req.value() ) );

    fp->SetParent( b );
    fp->SetPosition( VECTOR2I( req.pos().x(), req.pos().y() ) );

    if( req.back() )
        fp->Flip( fp->GetPosition(), FLIP_DIRECTION::LEFT_RIGHT );

    fp->SetOrientation( EDA_ANGLE( req.rot_decideg() / 10.0, DEGREES_T ) );

    MoveResponse out;
    out.set_source( source );
    FOOTPRINT* placed = fp.release();
    const std::string label = "add " + ref.ToStdString() + " (" + placed->GetFPID().Format().wx_str().ToStdString() + ")";

    runCommit(
            [&]( BOARD_COMMIT& aCommit )
            {
                for( PAD* pad : placed->Pads() )
                {
                    auto it = req.nets().find( pad->GetNumber().ToStdString() );
                    pad->SetNet( netFor( it != req.nets().end() ? wxString::FromUTF8( it->second ) : wxString(),
                                         aCommit, out ) );
                }

                aCommit.Add( placed );
                out.add_added( ref.ToStdString() );
                return std::vector<KIID>{ placed->m_Uuid };
            },
            wxString::FromUTF8( "Agent: " + label ), out );

    settleNewNets();

    // Redo puts this exact footprint back; keep a detached copy of it.
    HISTORY_ENTRY entry;
    entry.label = label;
    entry.added.push_back( detach( static_cast<FOOTPRINT*>( placed->Clone() ) ) );

    // the nets it made: undo takes out those nothing is on any more (as for sync_pcb)
    for( const std::string& n : out.created_nets() )
        entry.netsCreated.push_back( wxString::FromUTF8( n ) );

    out.set_history_label( entry.label );
    record( std::move( entry ) );
    return out;
}


HANDLER_RESULT<FetchLcscResponse>
KICADD_HANDLER_PCB::handleFetchLcsc( const HANDLER_CONTEXT<FetchLcsc>& aCtx )
{
    kicadd::lcsc::PART part;
    std::string        err;

    if( !kicadd::lcsc::FetchPart( aCtx.Request.lcsc(), aCtx.Request.refresh(), part, err, !aCtx.Request.no_model(),
                                  !aCtx.Request.keep_silk() ) )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, err ) );

    for( const auto& [pin, type] : aCtx.Request.pin_types() )
        part.pinTypeSet[pin] = type;

    FetchLcscResponse out;
    out.set_model( part.modelNote );
    out.set_lcsc( part.lcsc );
    out.set_title( part.title );
    out.set_package( part.package );
    out.set_description( part.description );
    out.set_datasheet( part.datasheet );
    out.set_from_cache( part.fromCache );
    out.set_attribution( part.local ? kicadd::lcsc::LOCAL_ATTRIBUTION : kicadd::lcsc::ATTRIBUTION );
    out.set_local( part.local );

    LcscStock* st = out.mutable_stock();
    st->set_stock( part.stock );
    st->set_price_usd( part.priceUsd );
    st->set_min_qty( part.minQty );
    st->set_url( part.url );
    st->set_jlc_smt( part.jlcSmt );
    st->set_jlc_class( part.jlcClass );
    st->set_as_of( part.asOf );
    st->set_index_note( kicadd::lcsc::IndexComparison( part ) );

    std::string note = part.note;

    if( BOARD* b = board() )
    {
        kicadd::lcsc::SAVED saved;

        if( kicadd::lcsc::SaveToProjectLibrary( b, part, saved, err, aCtx.Request.refresh() ) )
        {
            out.set_lib_id( saved.libId );
            out.set_file( saved.file );
            out.set_registered( saved.registered );

            if( !saved.note.empty() )
                note += ( note.empty() ? "" : "; " ) + saved.note;

            // M4b: the schematic symbol, into the project's lcsc.kicad_sym
            kicadd::lcsc::SAVED_SYMBOL sym;

            if( kicadd::lcsc::SaveSymbolToProjectLibrary( b, m_context->GetKiway(), part, sym, err,
                                                          aCtx.Request.refresh() ) )
            {
                LcscSymbol* s = out.mutable_symbol();
                s->set_lib_id( sym.libId );
                s->set_file( sym.file );
                s->set_reference( sym.reference );
                s->set_units( sym.units );
                s->set_registered( sym.registered );
                s->set_pin_types( sym.pinTypes );

                for( const auto& [number, name] : sym.pinNames )
                    ( *s->mutable_pin_names() )[number] = name;

                std::set<std::string> pads;

                // a shell's pads with no number: numbered as its pin, the footprint saved again
                bool        renumbered = false;
                std::string shell = kicadd::lcsc::NumberUnnumberedPads( part, sym.pins, aCtx.Request.unnumbered_pads(),
                                                                         renumbered );
                kicadd::lcsc::SAVED again;

                if( renumbered && !kicadd::lcsc::SaveToProjectLibrary( b, part, again, err, true ) )
                    shell += " (the footprint could not be saved again: " + err + ")";

                if( !shell.empty() )
                    note += ( note.empty() ? "" : "; " ) + shell;

                for( const PAD* pad : part.footprint->Pads() )
                {
                    if( !pad->GetNumber().IsEmpty() )
                        pads.insert( pad->GetNumber().ToStdString() );
                }

                std::set<std::string> pins( sym.pins.begin(), sym.pins.end() );

                for( const std::string& p : sym.pins )
                {
                    s->add_pins( p );

                    if( !pads.count( p ) )
                        s->add_pins_without_pad( p );
                }

                for( const std::string& p : pads )
                {
                    if( !pins.count( p ) )
                        s->add_pads_without_pin( p );
                }

                if( !sym.note.empty() )
                    note += ( note.empty() ? "" : "; " ) + sym.note;
            }
            else
            {
                note += ( note.empty() ? "" : "; " ) + std::string( "symbol not saved: " ) + err;
            }
        }
        else
        {
            note += ( note.empty() ? "" : "; " ) + std::string( "not saved: " ) + err;
        }
    }

    if( std::string silk = kicadd::lcsc::SilkNote( part ); !silk.empty() && note.find( "kept lcsc.pretty/" ) == std::string::npos )
        note += ( note.empty() ? "" : "; " ) + silk;

    out.set_note( note );

    for( const BOARD_ITEM* item : part.footprint->GraphicalItems() )
    {
        if( item->GetLayer() == F_CrtYd )
        {
            BOX2I box = item->GetBoundingBox();
            out.mutable_courtyard()->set_x( box.GetWidth() );
            out.mutable_courtyard()->set_y( box.GetHeight() );
            break;
        }
    }

    for( const PAD* pad : part.footprint->Pads() )
    {
        LcscPad* p = out.add_pads();
        p->set_number( pad->GetNumber().ToStdString() );
        p->mutable_pos()->set_x( pad->GetPosition().x );
        p->mutable_pos()->set_y( pad->GetPosition().y );
        BOX2I box = pad->GetBoundingBox();
        p->mutable_size()->set_x( box.GetWidth() );
        p->mutable_size()->set_y( box.GetHeight() );
        p->set_tht( pad->GetAttribute() == PAD_ATTRIB::PTH || pad->GetAttribute() == PAD_ATTRIB::NPTH );
    }

    return out;
}


void KICADD_HANDLER_PCB::notePairOrder( const std::vector<FOOTPRINT*>& aMoved, MoveResponse& aOut )
{
    if( aMoved.empty() )
        return;

    std::map<int, int> pairs = kicadd::DiffPairNets( *board() );

    if( pairs.empty() )
        return;

    std::set<const FOOTPRINT*> moved( aMoved.begin(), aMoved.end() );
    std::set<const FOOTPRINT*> protection;   // ESD / TVS: on a branch, not the pair's way

    for( const FOOTPRINT* fp : board()->Footprints() )
    {
        if( kicadd::IsProtectionPart( fp ) )
            protection.insert( fp );
    }

    kicadd::PAIR_ORDER order = kicadd::CheckPairOrder( *board(), pairs, &moved, &protection );

    if( order.crossed > 0 )
        aOut.add_notes( order.line );
}


void KICADD_HANDLER_PCB::noteStaleFills( const HISTORY_ENTRY& aEntry, MoveResponse& aOut ) const
{
    // An edit of zones, the outline or the layers: the fills there are were made for the other state
    bool touches = aEntry.setupBefore || !aEntry.zonesBefore.empty() || !aEntry.teardropFlags.empty()
                   || aEntry.label.rfind( "stitch", 0 ) == 0 || !aEntry.tracksRemoved.empty()
                   || !aEntry.tracksAdded.empty();

    for( const std::vector<HISTORY_ENTRY::ITEM_SNAPSHOT>* list : { &aEntry.itemsRemoved, &aEntry.itemsAdded } )
    {
        for( const HISTORY_ENTRY::ITEM_SNAPSHOT& snap : *list )
            touches = touches || snap.item->Type() == PCB_ZONE_T || snap.item->GetLayer() == Edge_Cuts;
    }

    if( !touches )
        return;

    for( const ZONE* zone : board()->Zones() )
    {
        if( !zone->GetIsRuleArea() && zone->IsFilled() )
        {
            aOut.add_notes( "the zone fills are out of date after this: refill_zones (until then unconnected counts "
                            "what the old fills leave open)" );
            aOut.set_fills_stale( true );
            return;
        }
    }
}


bool KICADD_HANDLER_PCB::applyHistory( const HISTORY_ENTRY& aEntry, bool aUndo, MoveResponse& aOut )
{
    BOARD* b = board();

    if( aEntry.rulesBefore && aEntry.rulesAfter )
    {
        const kicadd::rules::STATE& expect = aUndo ? *aEntry.rulesAfter : *aEntry.rulesBefore;
        const kicadd::rules::STATE& target = aUndo ? *aEntry.rulesBefore : *aEntry.rulesAfter;
        kicadd::rules::STATE        now = kicadd::rules::Capture( *b );

        if( now == target )
        {
            aOut.set_already_there( 1 );
            return false;
        }

        if( !( now == expect ) )
        {
            aOut.add_missing( "design rules (changed since; left as they are)" );
            return false;
        }

        kicadd::rules::Apply( *b, target );
        rulesChanged();
        // no item moved, so no commit counted them: the board's count, ratsnest brought up to date
        fillUnconnected( aOut, unconnectedNow( b, m_deferMinPads ) );
        return true;
    }

    if( aEntry.setupBefore && aEntry.setupAfter )
    {
        const kicadd::setup::STATE& expect = aUndo ? *aEntry.setupAfter : *aEntry.setupBefore;
        const kicadd::setup::STATE& target = aUndo ? *aEntry.setupBefore : *aEntry.setupAfter;
        kicadd::setup::STATE        now = kicadd::setup::Capture( *b );

        if( now == target )
        {
            aOut.set_already_there( 1 );
            return false;
        }

        if( !( now == expect ) )
        {
            aOut.add_missing( "layers / stackup (changed since; left as they are)" );
            return false;
        }

        std::string err;

        if( !kicadd::setup::Changed( *b, now, { target.copperLayers }, err ) )
        {
            aOut.add_missing( "layers / stackup (" + err + ")" );
            return false;
        }

        kicadd::setup::Apply( *b, target );
        setupChanged();
        fillUnconnected( aOut, unconnectedNow( b, m_deferMinPads ) );
        return true;
    }

    if( !aEntry.shifted.empty() )
        return applyShift( aEntry, aUndo, aOut );

    if( !aEntry.teardropFlags.empty() )
    {
        std::vector<std::pair<BOARD_CONNECTED_ITEM*, bool>> todo;
        int already = 0, changed = 0;

        for( const HISTORY_ENTRY::TEARDROP_FLAG& f : aEntry.teardropFlags )
        {
            BOARD_ITEM* item = b->ResolveItem( f.id, true );
            auto*       ci = item && ( item->Type() == PCB_PAD_T || item->Type() == PCB_VIA_T )
                                     ? static_cast<BOARD_CONNECTED_ITEM*>( item ) : nullptr;
            const bool  target = aUndo ? f.before : f.after;

            if( !ci )
                continue;    // the part or via is gone: nothing to switch
            else if( ci->GetTeardropParams().m_Enabled == target )
                already++;
            else
                todo.emplace_back( ci, target );
        }

        aOut.set_already_there( already );

        if( todo.empty() )
            return false;

        runCommit(
                [&]( BOARD_COMMIT& aCommit )
                {
                    for( auto& [ci, on] : todo )
                    {
                        aCommit.Modify( ci );
                        ci->SetTeardropsEnabled( on );
                        changed++;
                    }

                    return std::vector<KIID>();
                },
                wxString::FromUTF8( std::string( "Agent: " ) + ( aUndo ? "undo " : "redo " ) + aEntry.label ), aOut );
        return changed > 0;
    }

    if( !aEntry.zonesBefore.empty() )
    {
        const std::vector<ZONE_STATE>& expect = aUndo ? aEntry.zonesAfter : aEntry.zonesBefore;
        const std::vector<ZONE_STATE>& target = aUndo ? aEntry.zonesBefore : aEntry.zonesAfter;
        std::vector<std::pair<ZONE*, const ZONE_STATE*>> todo;
        int already = 0;

        for( size_t i = 0; i < target.size(); ++i )
        {
            BOARD_ITEM* item = b->ResolveItem( target[i].id, true );
            ZONE*       zone = item && item->Type() == PCB_ZONE_T ? static_cast<ZONE*>( item ) : nullptr;

            if( !zone )
                aOut.add_missing( "zone " + target[i].id.AsStdString() + " (gone)" );
            else if( zoneStateOf( zone ) == target[i] )
                already++;
            else if( zoneStateOf( zone ) == expect[i] )
                todo.emplace_back( zone, &target[i] );
            else
                aOut.add_missing( "zone " + zone->GetNetname().ToStdString() + " (changed since; left as is)" );
        }

        aOut.set_already_there( already );

        if( todo.empty() )
            return false;

        runCommit(
                [&]( BOARD_COMMIT& aCommit )
                {
                    for( auto& [zone, st] : todo )
                    {
                        aCommit.Modify( zone );
                        setZoneState( zone, *st );
                    }

                    return std::vector<KIID>();
                },
                wxString::FromUTF8( std::string( "Agent: " ) + ( aUndo ? "undo " : "redo " ) + aEntry.label ), aOut );
        return true;
    }

    const std::vector<FP_SNAPSHOT>& toRemove = aUndo ? aEntry.added : aEntry.removed;
    const std::vector<FP_SNAPSHOT>& toAdd = aUndo ? aEntry.removed : aEntry.added;
    const std::vector<FP_STATE>&    states = aUndo ? aEntry.before : aEntry.after;

    auto resolve = [&]( const KIID& aId ) -> FOOTPRINT*
    {
        BOARD_ITEM* item = b->ResolveItem( aId, true );
        return item && item->Type() == PCB_FOOTPRINT_T ? static_cast<FOOTPRINT*>( item ) : nullptr;
    };

    std::vector<FOOTPRINT*>                                removing;
    std::vector<std::pair<FOOTPRINT*, const FP_STATE*>>    modifying;
    std::vector<const FP_SNAPSHOT*>                        adding;

    // A footprint to remove that is gone, or one to put back that is there, was already taken
    // care of (the editor's undo / redo of the agent's commit).
    int alreadyDone = 0;

    // Tracks deleted by the entry: undo puts them back, redo takes them out again.
    std::vector<const TRACK_SNAPSHOT*> trackAdd;
    std::vector<PCB_TRACK*>            trackRemove;

    // ... and tracks it added (route): undo takes them out, redo puts them back.
    for( const std::vector<TRACK_SNAPSHOT>* list : { &aEntry.tracksRemoved, &aEntry.tracksAdded } )
    {
        const bool putBack = ( list == &aEntry.tracksRemoved ) == aUndo;

        for( const TRACK_SNAPSHOT& snap : *list )
        {
            BOARD_ITEM* item = b->ResolveItem( snap.track->m_Uuid, true );
            PCB_TRACK*  onBoard = item && ( item->Type() == PCB_TRACE_T || item->Type() == PCB_ARC_T
                                            || item->Type() == PCB_VIA_T )
                                          ? static_cast<PCB_TRACK*>( item ) : nullptr;

            if( putBack && !onBoard )
                trackAdd.push_back( &snap );
            else if( !putBack && onBoard )
                trackRemove.push_back( onBoard );
            else
                ++alreadyDone;
        }
    }

    // Board graphics and zones it added (taken out by undo) / removed (put back)
    std::vector<const HISTORY_ENTRY::ITEM_SNAPSHOT*> itemAdd;
    std::vector<BOARD_ITEM*>                         itemRemove;

    for( const std::vector<HISTORY_ENTRY::ITEM_SNAPSHOT>* list : { &aEntry.itemsRemoved, &aEntry.itemsAdded } )
    {
        const bool putBack = ( list == &aEntry.itemsRemoved ) == aUndo;

        for( const HISTORY_ENTRY::ITEM_SNAPSHOT& snap : *list )
        {
            BOARD_ITEM* onBoard = b->ResolveItem( snap.item->m_Uuid, true );

            if( putBack && !onBoard )
                itemAdd.push_back( &snap );
            else if( !putBack && onBoard )
                itemRemove.push_back( onBoard );
            else
                ++alreadyDone;
        }
    }

    // Board items changed in place (pcb_text): swapped back / forth whole
    std::vector<std::pair<BOARD_ITEM*, const HISTORY_ENTRY::ITEM_SNAPSHOT*>> itemSwap;

    for( const auto& [was, is] : aEntry.itemsChanged )
    {
        const HISTORY_ENTRY::ITEM_SNAPSHOT& target = aUndo ? was : is;
        const HISTORY_ENTRY::ITEM_SNAPSHOT& expect = aUndo ? is : was;
        BOARD_ITEM*                         onBoard = b->ResolveItem( target.item->m_Uuid, true );
        auto same = []( const BOARD_ITEM& aA, const BOARD_ITEM& aB )
        {
            return aA.Type() == aB.Type() && aA.GetLayer() == aB.GetLayer() && aA.IsLocked() == aB.IsLocked() && aA == aB;
        };

        if( !onBoard )
            aOut.add_missing( "a board item (gone)" );
        else if( same( *onBoard, *target.item ) )
            ++alreadyDone;
        else if( same( *onBoard, *expect.item ) )
            itemSwap.emplace_back( onBoard, &target );
        else
            aOut.add_missing( "a board item (changed since; left as is)" );
    }

    for( const FP_SNAPSHOT& snap : toRemove )
    {
        if( FOOTPRINT* fp = resolve( snap.fp->m_Uuid ) )
            removing.push_back( fp );
        else
            ++alreadyDone;
    }

    for( const FP_SNAPSHOT& snap : toAdd )
    {
        if( resolve( snap.fp->m_Uuid ) )
            ++alreadyDone;
        else
            adding.push_back( &snap );
    }

    // A footprint someone else changed after this entry (the user in the editor or the web
    // view) is left alone: undo/redo only takes back the agent's own edit.
    const std::vector<FP_STATE>& expected = aUndo ? aEntry.after : aEntry.before;

    auto unchanged = [&]( const FOOTPRINT* aFp )
    {
        for( const FP_STATE& e : expected )
        {
            if( e.id == aFp->m_Uuid )
            {
                return stateOf( aFp, e.withFields, e.withText ) == e;
            }
        }

        return true;
    };

    // Already where this entry would put it: someone undid / redid it elsewhere (the editor's
    // Ctrl+Z on the agent's commit). Nothing to do for it, and not "changed by someone else".
    auto atTarget = [&]( const FOOTPRINT* aFp, const FP_STATE& aSt )
    {
        return stateOf( aFp, aSt.withFields, aSt.withText ) == aSt;
    };

    // sync_pcb: footprints it changed are swapped back / forth whole; tracks and zones it moved
    // to another net go back to the old one
    std::vector<std::pair<FOOTPRINT*, const FP_SNAPSHOT*>> swapping;
    std::vector<std::pair<BOARD_CONNECTED_ITEM*, wxString>> renetting;

    for( const auto& [was, is] : aEntry.replaced )
    {
        const FP_SNAPSHOT& target = aUndo ? was : is;
        const FP_SNAPSHOT& expect = aUndo ? is : was;

        if( FOOTPRINT* fp = resolve( target.fp->m_Uuid ) )
        {
            if( matches( fp, target ) )
                ++alreadyDone;
            else if( matches( fp, expect ) )
                swapping.emplace_back( fp, &target );
            else
                aOut.add_missing( fp->GetReference().ToStdString() + " (changed since; left as is)" );
        }
        else
        {
            aOut.add_missing( target.fp->GetReference().ToStdString() + " (gone)" );
        }
    }

    for( const HISTORY_ENTRY::NET_CHANGE& nc : aEntry.netChanges )
    {
        BOARD_ITEM*           item = b->ResolveItem( nc.id, true );
        BOARD_CONNECTED_ITEM* ci = item && item->IsConnected() ? static_cast<BOARD_CONNECTED_ITEM*>( item ) : nullptr;
        const wxString&       target = aUndo ? nc.before : nc.after;
        const wxString&       expect = aUndo ? nc.after : nc.before;

        if( !ci )
            continue;   // deleted since: nothing to put on a net

        wxString now = ci->GetNetCode() > 0 ? ci->GetNetname() : wxString();

        if( now == target )
            ++alreadyDone;
        else if( now == expect )
            renetting.emplace_back( ci, target );
    }

    int alreadyThere = alreadyDone;

    for( const FP_STATE& st : states )
    {
        if( FOOTPRINT* fp = resolve( st.id ) )
        {
            if( atTarget( fp, st ) )
                ++alreadyThere;
            else if( unchanged( fp ) )
                modifying.emplace_back( fp, &st );
            else
                aOut.add_missing( fp->GetReference().ToStdString() + " (changed since; left as is)" );
        }
        else
        {
            aOut.add_missing( st.id.AsStdString() );
        }
    }

    aOut.set_already_there( alreadyThere );

    // Undoing a sync: the nets it made that nothing will be on any more
    std::vector<NETINFO_ITEM*> netsGone;

    // ... and the nets of footprints leaving the board (undo of an add, redo of a delete) that
    // nothing else is on: a deleted part's own nets do not stay behind empty
    std::set<wxString> netCandidates;

    if( aUndo )
        netCandidates.insert( aEntry.netsCreated.begin(), aEntry.netsCreated.end() );

    for( const FOOTPRINT* fp : removing )
    {
        for( const PAD* pad : fp->Pads() )
        {
            if( pad->GetNetCode() > 0 )
                netCandidates.insert( pad->GetNetname() );
        }
    }

    if( !netCandidates.empty() )
    {
        std::set<const BOARD_ITEM*> leaving( removing.begin(), removing.end() );
        std::set<wxString>          used;

        for( const PCB_TRACK* t : trackRemove )
            leaving.insert( t );

        for( const auto& [fp, snap] : swapping )
            leaving.insert( fp );

        std::map<const BOARD_ITEM*, wxString> renamed;

        for( const auto& [item, net] : renetting )
            renamed[item] = net;

        auto use = [&]( const BOARD_CONNECTED_ITEM* aItem )
        {
            if( leaving.count( aItem ) || leaving.count( aItem->GetParentFootprint() ) )
                return;

            auto it = renamed.find( aItem );
            used.insert( it != renamed.end() ? it->second : aItem->GetNetname() );
        };

        for( const FOOTPRINT* fp : b->Footprints() )
        {
            for( const PAD* pad : fp->Pads() )
                use( pad );
        }

        for( const PCB_TRACK* t : b->Tracks() )
            use( t );

        for( const ZONE* z : b->Zones() )
            use( z );

        for( const FP_SNAPSHOT* snap : adding )
            used.insert( snap->padNets.begin(), snap->padNets.end() );

        for( const auto& [fp, snap] : swapping )
            used.insert( snap->padNets.begin(), snap->padNets.end() );

        for( const TRACK_SNAPSHOT* snap : trackAdd )
            used.insert( snap->net );

        for( const wxString& name : netCandidates )
        {
            if( NETINFO_ITEM* net = b->FindNet( name ); net && net->GetNetCode() > 0 && !used.count( name ) )
                netsGone.push_back( net );
        }
    }

    if( removing.empty() && adding.empty() && modifying.empty() && trackAdd.empty() && trackRemove.empty()
        && swapping.empty() && renetting.empty() && netsGone.empty() && itemAdd.empty() && itemRemove.empty()
        && itemSwap.empty() )
        return false;

    runCommit(
            [&]( BOARD_COMMIT& aCommit )
            {
                std::vector<KIID> ids;

                for( FOOTPRINT* fp : removing )
                {
                    aOut.add_removed( fp->GetReference().ToStdString() );
                    aCommit.Remove( fp );
                }

                for( const FP_SNAPSHOT* snap : adding )
                {
                    FOOTPRINT* fp = instantiate( *snap, aCommit, aOut );
                    aCommit.Add( fp );
                    aOut.add_added( fp->GetReference().ToStdString() );
                    ids.push_back( fp->m_Uuid );
                }

                for( auto& [fp, st] : modifying )
                {
                    aCommit.Modify( fp );
                    setState( fp, *st, view() );
                    ids.push_back( fp->m_Uuid );
                }

                for( const TRACK_SNAPSHOT* snap : trackAdd )
                {
                    PCB_TRACK* t = static_cast<PCB_TRACK*>( snap->track->Clone() );   // same KIID
                    t->SetParent( b );
                    t->SetNet( netFor( snap->net, aCommit, aOut ) );
                    aCommit.Add( t );
                }

                for( PCB_TRACK* t : trackRemove )
                    aCommit.Remove( t );

                for( auto& [fp, snap] : swapping )
                {
                    // put back whole (sync_pcb: value, fields, pads, nets); reported as moved
                    // (and checked by the local DRC) only when it is somewhere else now
                    const bool moves = fp->GetPosition() != snap->fp->GetPosition()
                                       || fp->GetOrientation() != snap->fp->GetOrientation()
                                       || fp->GetLayer() != snap->fp->GetLayer();
                    aCommit.Remove( fp );
                    FOOTPRINT* back = instantiate( *snap, aCommit, aOut );
                    aCommit.Add( back );

                    if( moves )
                        ids.push_back( back->m_Uuid );
                }

                for( auto& [item, net] : renetting )
                {
                    aCommit.Modify( item );
                    item->SetNet( netFor( net, aCommit, aOut ) );
                }

                for( NETINFO_ITEM* net : netsGone )
                {
                    aOut.add_removed_nets( net->GetNetname().ToStdString() );
                    aCommit.Remove( net );
                }

                for( const HISTORY_ENTRY::ITEM_SNAPSHOT* snap : itemAdd )
                {
                    BOARD_ITEM* item = static_cast<BOARD_ITEM*>( snap->item->Clone() );   // same KIID
                    item->SetParent( b );

                    if( item->IsConnected() )
                        static_cast<BOARD_CONNECTED_ITEM*>( item )->SetNet( netFor( snap->net, aCommit, aOut ) );

                    aCommit.Add( item );
                }

                for( BOARD_ITEM* item : itemRemove )
                    aCommit.Remove( item );

                for( auto& [item, snap] : itemSwap )
                {
                    aCommit.Modify( item );
                    std::unique_ptr<BOARD_ITEM> copy( static_cast<BOARD_ITEM*>( snap->item->Clone() ) );
                    item->SwapItemData( copy.get() );

                    // the snapshot keeps its net by name (a zone reshaped and taken back)
                    if( item->IsConnected() )
                        static_cast<BOARD_CONNECTED_ITEM*>( item )->SetNet( netFor( snap->net, aCommit, aOut ) );
                }

                return ids;
            },
            wxString::FromUTF8( std::string( "Agent: " ) + ( aUndo ? "undo " : "redo " ) + aEntry.label ),
            aOut );

    settleNewNets();

    aOut.set_changed( aOut.changed() + (int) swapping.size() );

    // a keepout put back, taken out or reshaped (a part's own too): looked at before the deletes below
    const auto keepout = []( const BOARD_ITEM* aItem )
    { return aItem->Type() == PCB_ZONE_T && static_cast<const ZONE*>( aItem )->GetIsRuleArea(); };
    const auto ownKeepout = [&]( const FOOTPRINT* aFp )
    { return std::any_of( aFp->Zones().begin(), aFp->Zones().end(), keepout ); };

    bool keepouts = std::any_of( itemRemove.begin(), itemRemove.end(), keepout )
                    || std::any_of( removing.begin(), removing.end(), ownKeepout );

    for( const HISTORY_ENTRY::ITEM_SNAPSHOT* snap : itemAdd )
        keepouts = keepouts || keepout( snap->item.get() );

    for( const auto& [item, snap] : itemSwap )
        keepouts = keepouts || keepout( item );

    for( const auto& [fp, snap] : swapping )
        keepouts = keepouts || ownKeepout( fp );

    // The snapshots stay in the history (undo/redo can repeat). Headless, the board copies we
    // just removed are referenced by nothing and ours to delete. In the desktop editor its undo
    // list owns them (Ctrl+Z puts that very object back): deleting them there would leave the
    // editor's undo pointing at freed memory.
    if( !editorOwnsUndo() )
    {
        for( FOOTPRINT* fp : removing )
            delete fp;

        for( PCB_TRACK* t : trackRemove )
            delete t;

        for( auto& [fp, snap] : swapping )
            delete fp;

        for( BOARD_ITEM* item : itemRemove )
            delete item;
    }

    if( keepouts )
        keepoutsChanged();

    aOut.set_tracks_removed( (int) trackRemove.size() );
    return true;
}


void KICADD_HANDLER_PCB::fillHistory( HistoryResponse& aOut ) const
{
    for( const HISTORY_ENTRY& e : m_undo )
        aOut.add_undo( e.label );

    for( const HISTORY_ENTRY& e : m_redo )
        aOut.add_redo( e.label );

    aOut.set_modified( m_context && m_context->IsContentModified() );

    if( const BOARD* b = m_context ? m_context->GetBoard() : nullptr )
    {
        aOut.set_disk_changed( kicadd::diskstamp::ChangedOnDisk( b->GetFileName() ) );
        aOut.set_project_changed( b->GetProject() && kicadd::diskstamp::ChangedOnDisk( b->GetProject()->GetProjectFullName() ) );
        aOut.set_settings_edited( m_settingsEdited );
    }
}


HANDLER_RESULT<HistoryResponse>
KICADD_HANDLER_PCB::handleUndo( const HANDLER_CONTEXT<Undo>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    if( !board() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    HistoryResponse out;

    if( !m_undo.empty() )
    {
        HISTORY_ENTRY entry = std::move( m_undo.back() );
        m_undo.pop_back();

        // most entries go through a commit, which tells the Co-pilot log itself
        const long long logged = kicadd::COPILOT::Get().EditCount();

        out.set_ok( applyHistory( entry, true, *out.mutable_result() ) );
        out.set_label( entry.label );

        if( out.ok() && kicadd::COPILOT::Get().EditCount() == logged )
            kicadd::COPILOT::Get().Edit( wxString::FromUTF8( "undo " + entry.label ) );

        if( out.ok() )
            noteStaleFills( entry, *out.mutable_result() );

        // Nothing applied because it had all been done already (the editor's Ctrl+Z / Ctrl+Y on
        // the agent's commit): the entry still moves across, so the history matches the board.
        bool alreadyDone = !out.ok() && out.result().missing().empty()
                           && out.result().already_there() > 0;

        if( out.ok() || alreadyDone )
            m_redo.push_back( std::move( entry ) );
    }

    fillHistory( out );
    return out;
}


HANDLER_RESULT<HistoryResponse>
KICADD_HANDLER_PCB::handleRedo( const HANDLER_CONTEXT<Redo>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    if( !board() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    HistoryResponse out;

    if( !m_redo.empty() )
    {
        HISTORY_ENTRY entry = std::move( m_redo.back() );
        m_redo.pop_back();

        const long long logged = kicadd::COPILOT::Get().EditCount();

        out.set_ok( applyHistory( entry, false, *out.mutable_result() ) );
        out.set_label( entry.label );

        if( out.ok() && kicadd::COPILOT::Get().EditCount() == logged )
            kicadd::COPILOT::Get().Edit( wxString::FromUTF8( "redo " + entry.label ) );

        if( out.ok() )
            noteStaleFills( entry, *out.mutable_result() );

        // Nothing applied because it had all been done already (the editor's Ctrl+Z / Ctrl+Y on
        // the agent's commit): the entry still moves across, so the history matches the board.
        bool alreadyDone = !out.ok() && out.result().missing().empty()
                           && out.result().already_there() > 0;

        if( out.ok() || alreadyDone )
            m_undo.push_back( std::move( entry ) );
    }

    fillHistory( out );
    return out;
}


HANDLER_RESULT<HistoryResponse>
KICADD_HANDLER_PCB::handleGetHistory( const HANDLER_CONTEXT<GetHistory>& aCtx )
{
    HistoryResponse out;
    out.set_ok( true );
    fillHistory( out );
    return out;
}


HANDLER_RESULT<RefillGuardResponse>
KICADD_HANDLER_PCB::handleRefillGuard( const HANDLER_CONTEXT<RefillGuard>& aCtx )
{
    BOARD* b = board();

    if( !b || !m_context )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    RefillGuardResponse out;
    const bool          modified = m_context->IsContentModified();

    if( aCtx.Request.arm() )
    {
        // armed only on a board that matches its file: there is nothing to restore otherwise
        m_refillGuard = {};

        if( !modified && feed() )
            m_refillGuard = { true, b, feed()->NonFillRevision() };

        out.set_modified( modified );
        return out;
    }

    const auto guard = m_refillGuard;
    m_refillGuard = {};

    if( !guard.armed )
        out.set_note( "the board had unsaved changes before" );
    else if( guard.board != b || !feed() )
        out.set_note( "another board was opened" );
    else if( feed()->NonFillRevision() != guard.nonFill )
        out.set_note( "the board was edited meanwhile" );
    else if( modified )
    {
        // only zone fills (and DRC markers) changed: the board still matches its file
        m_context->SetContentModified( false );
        out.set_restored( true );

        TOOL_MANAGER* mgr = m_context->GetToolManager();

        // the editor's title loses its "*", and closing it asks nothing
        if( auto* frame = mgr ? dynamic_cast<PCB_EDIT_FRAME*>( mgr->GetToolHolder() ) : nullptr )
            frame->UpdateTitle();
    }

    out.set_modified( m_context->IsContentModified() );
    return out;
}


HANDLER_RESULT<LocalDrcResponse>
KICADD_HANDLER_PCB::handleCheckLocalDrc( const HANDLER_CONTEXT<CheckLocalDrc>& aCtx )
{
    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    LocalDrcResponse        out;
    std::vector<FOOTPRINT*> targets;

    for( const std::string& ref : aCtx.Request.refs() )
    {
        if( FOOTPRINT* fp = b->FindFootprintByReference( wxString::FromUTF8( ref ) ) )
            targets.push_back( fp );
        else
            out.add_missing( ref );
    }

    auto d0 = std::chrono::steady_clock::now();

    for( DrcViolation& v : kicadd::RunLocalDrc( b, targets ) )
        *out.add_drc() = std::move( v );

    out.set_drc_us( std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - d0 ).count() );
    return out;
}


namespace
{

struct CONN_SNAPSHOT
{
    std::vector<std::pair<const BOARD_CONNECTED_ITEM*, int>> itemNets;
    std::vector<size_t>                                      netEdges;
    unsigned                                                 unconnected = 0;
};


CONN_SNAPSHOT snapshotConnectivity( BOARD* aBoard )
{
    CONN_SNAPSHOT snap;

    for( const FOOTPRINT* fp : aBoard->Footprints() )
    {
        for( const PAD* pad : fp->Pads() )
            snap.itemNets.emplace_back( pad, pad->GetNetCode() );
    }

    for( const PCB_TRACK* t : aBoard->Tracks() )
        snap.itemNets.emplace_back( t, t->GetNetCode() );

    for( const ZONE* z : aBoard->Zones() )
        snap.itemNets.emplace_back( z, z->GetNetCode() );

    std::shared_ptr<CONNECTIVITY_DATA> conn = aBoard->GetConnectivity();

    for( int net = 1; net < conn->GetNetCount(); ++net )
    {
        RN_NET* rn = conn->GetRatsnestForNet( net );
        snap.netEdges.push_back( rn ? rn->GetEdges().size() : 0 );
    }

    snap.unconnected = conn->GetUnconnectedCount( false );
    return snap;
}


std::string handleOf( const BOARD_CONNECTED_ITEM* aItem )
{
    if( aItem->Type() == PCB_PAD_T )
        return describePad( static_cast<const PAD*>( aItem ) ).handle();

    return shortId( aItem );
}

} // namespace


HANDLER_RESULT<VerifyConnectivityResponse>
KICADD_HANDLER_PCB::handleVerifyConnectivity( const HANDLER_CONTEXT<VerifyConnectivity>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    constexpr int MAX_REPORTED = 50;

    CONN_SNAPSHOT before = snapshotConnectivity( b );

    auto t0 = std::chrono::steady_clock::now();
    b->BuildConnectivity();
    auto t1 = std::chrono::steady_clock::now();

    CONN_SNAPSHOT after = snapshotConnectivity( b );

    VerifyConnectivityResponse out;
    out.set_items_checked( static_cast<int>( before.itemNets.size() ) );
    out.set_nets_checked( static_cast<int>( std::min( before.netEdges.size(), after.netEdges.size() ) ) );
    out.set_unconnected_before( static_cast<int>( before.unconnected ) );
    out.set_unconnected_after( static_cast<int>( after.unconnected ) );
    out.set_rebuild_us( std::chrono::duration_cast<std::chrono::microseconds>( t1 - t0 ).count() );

    for( size_t i = 0; i < before.itemNets.size() && i < after.itemNets.size(); ++i )
    {
        if( before.itemNets[i].second != after.itemNets[i].second
                && out.item_mismatches_size() < MAX_REPORTED )
        {
            out.add_item_mismatches( handleOf( before.itemNets[i].first ) + ": "
                                     + netName( b, before.itemNets[i].second ) + " -> "
                                     + netName( b, after.itemNets[i].second ) );
        }
    }

    for( size_t i = 0; i < before.netEdges.size() && i < after.netEdges.size(); ++i )
    {
        if( before.netEdges[i] != after.netEdges[i] && out.net_mismatches_size() < MAX_REPORTED )
        {
            out.add_net_mismatches( netName( b, static_cast<int>( i ) + 1 ) + ": "
                                    + std::to_string( before.netEdges[i] ) + " -> "
                                    + std::to_string( after.netEdges[i] ) );
        }
    }

    return out;
}


namespace
{

/// FNV-1a over a byte range, combined order-independently by the caller (sum of item hashes).
uint64_t fnv1a( const void* aData, size_t aLen, uint64_t aSeed = 1469598103934665603ULL )
{
    const unsigned char* p = static_cast<const unsigned char*>( aData );
    uint64_t             h = aSeed;

    for( size_t i = 0; i < aLen; ++i )
    {
        h ^= p[i];
        h *= 1099511628211ULL;
    }

    return h;
}


uint64_t hashStr( const std::string& aStr, uint64_t aSeed = 1469598103934665603ULL )
{
    return fnv1a( aStr.data(), aStr.size(), aSeed );
}


template <typename T>
uint64_t hashPod( const T& aValue, uint64_t aSeed )
{
    return fnv1a( &aValue, sizeof( T ), aSeed );
}

} // namespace


HANDLER_RESULT<StateDigestResponse>
KICADD_HANDLER_PCB::handleGetStateDigest( const HANDLER_CONTEXT<GetStateDigest>& aCtx )
{
    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    StateDigestResponse out;
    uint64_t            netHash = 0, tdHash = 0, rnHash = 0;
    int                 teardrops = 0;

    auto addNet = [&]( const BOARD_CONNECTED_ITEM* aItem )
    {
        netHash += hashPod( aItem->GetNetCode(), hashStr( aItem->m_Uuid.AsStdString() ) );
    };

    for( const FOOTPRINT* fp : b->Footprints() )
    {
        for( const PAD* pad : fp->Pads() )
            addNet( pad );
    }

    for( const PCB_TRACK* t : b->Tracks() )
        addNet( t );

    for( const ZONE* z : b->Zones() )
    {
        addNet( z );

        if( !z->IsTeardropArea() )
            continue;

        ++teardrops;
        uint64_t h = hashStr( z->m_Uuid.AsStdString() );
        h = hashPod( z->GetAssignedPriority(), h );

        for( auto it = z->Outline()->CIterate(); it; ++it )
        {
            h = hashPod( it->x, h );
            h = hashPod( it->y, h );
        }

        tdHash += h;
    }

    std::shared_ptr<CONNECTIVITY_DATA> conn = b->GetConnectivity();

    for( int net = 1; net < conn->GetNetCount(); ++net )
    {
        RN_NET* rn = conn->GetRatsnestForNet( net );
        size_t  edges = rn ? rn->GetEdges().size() : 0;
        rnHash += hashPod( edges, hashPod( net, 1469598103934665603ULL ) );
    }

    out.set_net_hash( netHash );
    out.set_ratsnest_hash( rnHash );
    out.set_teardrop_hash( tdHash );
    out.set_teardrops( teardrops );
    out.set_unconnected( static_cast<int>( conn->GetUnconnectedCount( false ) ) );
    return out;
}


HANDLER_RESULT<RatsnestDeferralResponse>
KICADD_HANDLER_PCB::handleSetRatsnestDeferral( const HANDLER_CONTEXT<SetRatsnestDeferral>& aCtx )
{
    m_deferLargeNets = aCtx.Request.enabled();

    if( aCtx.Request.min_pads() > 0 )
        m_deferMinPads = aCtx.Request.min_pads();

    // Turning deferral off must not leave anything pending.
    if( !m_deferLargeNets && board() )
        board()->GetConnectivity()->FlushDeferredRatsnest();

    RatsnestDeferralResponse out;
    out.set_enabled( m_deferLargeNets );
    out.set_min_pads( m_deferMinPads );
    return out;
}


HANDLER_RESULT<FlushRatsnestResponse>
KICADD_HANDLER_PCB::handleFlushRatsnest( const HANDLER_CONTEXT<FlushRatsnest>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    auto t0 = std::chrono::steady_clock::now();
    std::shared_ptr<CONNECTIVITY_DATA> conn = b->GetConnectivity();

    FlushRatsnestResponse out;
    out.set_nets_flushed( conn->FlushDeferredRatsnest() );
    UNCONNECTED u = unconnectedNow( b, m_deferMinPads );
    out.set_unconnected( u.count );

    for( const std::string& n : u.large )
        out.add_large_included( n );
    out.set_elapsed_us( std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now() - t0 ).count() );
    return out;
}


HANDLER_RESULT<kicadd::render::RenderSnapshot>
KICADD_HANDLER_PCB::handleGetRenderSnapshot( const HANDLER_CONTEXT<kicadd::render::GetRenderSnapshot>& aCtx )
{
    if( !board() || !feed() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    kicadd::render::RenderSnapshot out;
    m_feed->Snapshot( out, !aCtx.Request.skip_art() );
    return out;
}


HANDLER_RESULT<kicadd::render::Art>
KICADD_HANDLER_PCB::handleGetArt( const HANDLER_CONTEXT<kicadd::render::GetArt>& aCtx )
{
    if( !board() || !feed() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    kicadd::render::Art out;
    m_feed->GetArt( { aCtx.Request.layers().begin(), aCtx.Request.layers().end() }, out );
    return out;
}


HANDLER_RESULT<kicadd::render::RenderChanges>
KICADD_HANDLER_PCB::handleGetChanges( const HANDLER_CONTEXT<kicadd::render::GetChanges>& aCtx )
{
    if( !board() || !feed() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    kicadd::render::RenderChanges out;
    m_feed->Changes( aCtx.Request.since(), out );
    return out;
}


HANDLER_RESULT<kicadd::render::Ratsnest>
KICADD_HANDLER_PCB::handleGetRatsnest( const HANDLER_CONTEXT<kicadd::render::GetRatsnest>& aCtx )
{
    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    std::shared_ptr<CONNECTIVITY_DATA> conn = b->GetConnectivity();

    if( aCtx.Request.flush() )
        conn->FlushDeferredRatsnest();

    kicadd::render::Ratsnest           out;
    std::unordered_map<int, int>       netIndex;

    conn->RunOnUnconnectedEdgesNoFlush(
            [&]( int aNet, const CN_EDGE& aEdge )
            {
                if( !aEdge.IsVisible() || !aEdge.GetSourceNode() || !aEdge.GetTargetNode() )
                    return true;

                auto [it, inserted] = netIndex.try_emplace( aNet, out.nets_size() );

                if( inserted )
                    out.add_nets( netName( b, aNet ) );

                const VECTOR2I a = aEdge.GetSourcePos(), z = aEdge.GetTargetPos();
                out.add_xy( a.x ); out.add_xy( a.y ); out.add_xy( z.x ); out.add_xy( z.y );
                out.add_net( it->second );
                return true;
            } );

    for( int net : conn->GetPendingRatsnestNets() )
        out.add_pending( netName( b, net ) );

    out.set_unconnected( static_cast<int>( conn->GetUnconnectedCountNoFlush( false ) ) );
    return out;
}


HANDLER_RESULT<kicadd::render::ZoneFills>
KICADD_HANDLER_PCB::handleGetZoneFills( const HANDLER_CONTEXT<kicadd::render::GetZoneFills>& aCtx )
{
    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    std::set<std::string> wanted( aCtx.Request.ids().begin(), aCtx.Request.ids().end() );

    auto addChain = []( const SHAPE_LINE_CHAIN& aChain, kicadd::render::Polyline* aOut )
    {
        for( int i = 0; i < aChain.PointCount(); ++i )
        {
            aOut->add_xy( aChain.CPoint( i ).x );
            aOut->add_xy( aChain.CPoint( i ).y );
        }
    };

    kicadd::render::ZoneFills out;
    const bool summary = aCtx.Request.summary();

    // the pieces of fill that touch nothing of their net (what the filler calls islands): a pour
    // that is all islands on a layer is kept by KiCad, as copper on no real net
    std::map<ZONE*, std::map<PCB_LAYER_ID, ISOLATED_ISLANDS>> islands;

    if( summary && aCtx.Request.islands() )
    {
        for( ZONE* zone : b->Zones() )
        {
            if( zone->GetIsRuleArea() || !zone->IsOnCopperLayer() || !zone->IsFilled() || zone->IsTeardropArea()
                || zone->IsCopperThieving() )
                continue;

            for( PCB_LAYER_ID layer : LSET( zone->GetLayerSet() & LSET::AllCuMask() ).Seq() )
                islands[zone][layer] = ISOLATED_ISLANDS();
        }

        if( !islands.empty() )
            // (as the connectivity is: rebuilding the zones in it here lost their unrouted
            // connections, and the count after a refill missed the islands DRC then listed)
            b->GetConnectivity()->FillIsolatedIslandsMap( islands, true );
    }

    for( const ZONE* zone : b->Zones() )
    {
        if( zone->GetIsRuleArea() || !zone->IsOnCopperLayer() || ( !zone->IsFilled() && !summary ) )
            continue;

        const std::string id = zone->m_Uuid.AsStdString();

        if( !wanted.empty() && !wanted.count( id ) )
            continue;

        for( PCB_LAYER_ID layer : LSET( zone->GetLayerSet() & LSET::AllCuMask() ).Seq() )
        {
            std::shared_ptr<SHAPE_POLY_SET> fill = zone->HasFilledPolysForLayer( layer )
                                                           ? zone->GetFilledPolysList( layer )
                                                           : nullptr;

            if( ( !fill || fill->OutlineCount() == 0 ) && !summary )
                continue;

            kicadd::render::ZoneFill* zf = out.add_fills();
            zf->set_id( id );
            zf->set_net( zone->GetNetCode() > 0 ? zone->GetNetname().ToStdString() : std::string() );
            zf->set_layer( LSET::Name( layer ).ToStdString() );
            zf->set_name( zone->GetZoneName().ToStdString( wxConvUTF8 ) );
            zf->set_pieces( fill ? fill->OutlineCount() : 0 );
            zf->set_area_mm2( fill ? fill->Area() / 1e12 : 0.0 );
            zf->set_outline_mm2( SHAPE_POLY_SET( *zone->Outline() ).Area() / 1e12 );
            zf->set_islands_removed( zone->GetIslandRemovalMode() != ISLAND_REMOVAL_MODE::NEVER );

            if( auto z = islands.find( const_cast<ZONE*>( zone ) ); z != islands.end() )
            {
                if( auto l = z->second.find( layer ); l != z->second.end() )
                    zf->set_floating( (int) l->second.m_IsolatedOutlines.size() );
            }

            if( summary || !fill )
                continue;

            for( int i = 0; i < fill->OutlineCount(); ++i )
            {
                kicadd::render::FillPoly* fp = zf->add_polys();
                addChain( fill->COutline( i ), fp->mutable_outline() );

                for( int h = 0; h < fill->HoleCount( i ); ++h )
                    addChain( fill->CHole( i, h ), fp->add_holes() );
            }
        }
    }

    return out;
}


HANDLER_RESULT<DescribeItemsResponse>
KICADD_HANDLER_PCB::handleDescribeItems( const HANDLER_CONTEXT<DescribeItems>& aCtx )
{
    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    DescribeItemsResponse out;

    for( const std::string& id : aCtx.Request.ids() )
    {
        DescribedItem* d = out.add_items();
        d->set_id( id );

        BOARD_ITEM* item = b->ResolveItem( KIID( id ), true );

        if( !item )
            continue;

        d->set_net( netOf( item ) );

        // the copper it is on: a bottom-side pad says B.Cu (the DRC marker's layer may not)
        if( item->Type() == PCB_PAD_T || item->Type() == PCB_VIA_T || item->Type() == PCB_TRACE_T || item->Type() == PCB_ARC_T )
        {
            LSEQ cu = LSET( item->GetLayerSet() & LSET::AllCuMask() ).CuStack();

            if( cu.size() == 1 )
                d->set_layer( LSET::Name( cu.front() ).ToStdString() );
            else if( cu.size() > 1 )
                d->set_layer( LSET::Name( cu.front() ).ToStdString() + "-" + LSET::Name( cu.back() ).ToStdString() );
        }

        switch( item->Type() )
        {
        case PCB_FOOTPRINT_T:
            d->set_kind( IK_FOOTPRINT );
            d->set_handle( static_cast<FOOTPRINT*>( item )->GetReference().ToStdString() );
            break;

        case PCB_PAD_T:
            d->set_kind( IK_PAD );
            d->set_handle( describePad( static_cast<PAD*>( item ) ).handle() );
            break;

        case PCB_TRACE_T: d->set_kind( IK_TRACK ); d->set_handle( shortId( item ) ); break;
        case PCB_ARC_T:   d->set_kind( IK_ARC );   d->set_handle( shortId( item ) ); break;
        case PCB_VIA_T:   d->set_kind( IK_VIA );   d->set_handle( "via:" + shortId( item ) ); break;

        case PCB_ZONE_T:
            d->set_kind( IK_ZONE );
            d->set_handle( "zone:" + ( d->net().empty() ? shortId( item ) : d->net() ) );
            break;

        default:
            if( const FOOTPRINT* fp = item->GetParentFootprint() )
            {
                d->set_kind( IK_FOOTPRINT );
                d->set_handle( fp->GetReference().ToStdString() + ":" + LSET::Name( item->GetLayer() ).ToStdString() );
            }
            else if( item->GetLayer() == Edge_Cuts )
            {
                d->set_kind( IK_SHAPE );
                d->set_handle( "edge" );
            }
            else
            {
                d->set_kind( item->Type() == PCB_SHAPE_T ? IK_SHAPE : IK_TEXT );
                d->set_handle( LSET::Name( item->GetLayer() ).ToStdString() + ":" + shortId( item ) );
            }

            break;
        }
    }

    return out;
}


HANDLER_RESULT<SyncFromSchematicResponse>
KICADD_HANDLER_PCB::handleSyncFromSchematic( const HANDLER_CONTEXT<SyncFromSchematic>& aCtx )
{
    BOARD* b = board();

    if( !b || b->GetFileName().IsEmpty() )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNHANDLED, "no saved board loaded" ) );

    if( auto err = busy() )
        return tl::unexpected( *err );

    // The project's root schematic: next to the board, same name
    wxFileName sch( b->GetFileName() );
    sch.SetExt( wxS( "kicad_sch" ) );

    KIWAY*      kiway = m_context->GetKiway();
    std::string text;
    bool        fromEditor = false;

    // An open Schematic Editor (desktop, project manager): its schematic as it is now, unsaved
    // edits included, the way Update PCB from Schematic asks for it
    if( kiway && kiway->Player( FRAME_SCH, false ) )
    {
        kiway->ExpressMail( FRAME_SCH, MAIL_SCH_GET_NETLIST, text );
        fromEditor = !text.empty() && text != MAIL_SCH_GET_NETLIST_CANCELLED;

        if( !fromEditor )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                              "the Schematic Editor gave no netlist" ) );
    }

    // the headless schematic's netlist from memory (kicadd-mcp asks the schematic side): the
    // user's file is not saved for it (beta.19 report: a dry run wrote the schematic)
    const bool given = !fromEditor && !aCtx.Request.netlist().empty();

    if( given )
        text = aCtx.Request.netlist();

    if( !fromEditor && !given && !sch.FileExists() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                          "no schematic " + sch.GetFullName().ToStdString() + " next to the board" ) );

    KIFACE_NETLIST_SCHEMATIC_SERVICE::Type netlister = nullptr;

    try
    {
        if( kiway && !fromEditor && !given )
            netlister = GetKifaceService<KIFACE_NETLIST_SCHEMATIC_SERVICE>( kiway->KiFACE( KIWAY::FACE_SCH ) );
    }
    catch( const IO_ERROR& e )
    {
        return tl::unexpected( makeError( ApiStatusCode::AS_UNIMPLEMENTED,
                                          "the schematic module could not be loaded: " + e.What().ToStdString() ) );
    }

    if( !fromEditor && !given && !netlister )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNIMPLEMENTED, "no schematic netlister available" ) );

    if( !fromEditor && !given && ( !( *netlister )( sch.GetFullPath(), text, kiway ) || text.empty() ) )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                          "the schematic could not be netlisted: " + text.substr( 0, 300 ) ) );

    // The netlist reader (and its footprint preloading) works from a file
    wxString netFile = wxFileName::CreateTempFileName( wxS( "kicadd-netlist" ) );

    {
        wxFFile f( netFile, wxS( "wb" ) );

        if( !f.IsOpened() || !f.Write( text.data(), text.size() ) )
            return tl::unexpected( makeError( ApiStatusCode::AS_UNKNOWN, "cannot write a temporary netlist" ) );
    }

    // The updater's report, each warning and error marked as such (the reply lists them first)
    struct MARKING_REPORTER : public WX_STRING_REPORTER
    {
        REPORTER& Report( const wxString& aText, SEVERITY aSeverity = RPT_SEVERITY_UNDEFINED ) override
        {
            wxString mark;

            if( aSeverity == RPT_SEVERITY_ERROR )
                mark = wxS( "error: " );
            else if( aSeverity == RPT_SEVERITY_WARNING )
                mark = wxS( "warning: " );

            return WX_STRING_REPORTER::Report( mark + aText, aSeverity );
        }
    };

    MARKING_REPORTER reporter;
    NETLIST          netlist;
    netlist.SetFindByTimeStamp( true );
    netlist.SetReplaceFootprints( aCtx.Request.update_footprints() );

    bool read = m_context->ReadNetlistFromFile( netFile, netlist, reporter );
    wxRemoveFile( netFile );

    if( !read )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                          "reading the netlist failed: " + reporter.GetMessages().ToStdString() ) );

    std::unique_ptr<BOARD_NETLIST_UPDATER> updater = m_context->MakeNetlistUpdater();
    updater->SetReporter( &reporter );
    updater->SetIsDryRun( aCtx.Request.dry_run() );
    updater->SetWillDrag( false );
    updater->SetLookupByTimestamp( true );
    updater->SetDeleteUnusedFootprints( aCtx.Request.delete_extra() );
    updater->SetReplaceFootprints( aCtx.Request.update_footprints() );
    updater->SetTransferGroups( false );
    updater->SetOverrideLocks( false );
    updater->SetKeepTextLayouts( true );   // a swapped footprint keeps its texts (as update_changed)
    updater->SetUpdateFields( true );

    // A footprint from the LCSC library may still carry the part number it was fetched for
    // (libraries saved before that was fixed): a symbol without an LCSC number clears it, so a
    // 1k resistor on the 10k's R0603 doesn't go into the BOM as the 10k. Only where there can be
    // a number (LCSC footprints, board footprints with one): an empty field on every other part
    // would make the updater report "Update fields" for all of them.
    std::set<wxString> withLcsc;

    for( FOOTPRINT* fp : b->Footprints() )
    {
        if( const PCB_FIELD* f = fp->GetField( wxS( "LCSC" ) ); f && !f->GetText().IsEmpty() )
            withLcsc.insert( fp->GetReference() );
    }

    for( unsigned i = 0; i < netlist.GetCount(); ++i )
    {
        COMPONENT* comp = netlist.GetComponent( i );
        auto       fields = comp->GetFields();

        if( fields.find( wxS( "LCSC" ) ) == fields.end()
            && ( withLcsc.count( comp->GetReference() ) || comp->GetFPID().GetLibNickname() == "LCSC" ) )
        {
            fields[wxS( "LCSC" )] = wxEmptyString;
            comp->SetFields( fields );
        }
    }

    // A symbol whose footprint is not on the board yet, while a footprint of the same reference
    // is (placed by hand, or linked to another symbol): the updater adds a second one, and the
    // BOM and the placement file get the reference twice.
    int ownWarnings = 0;

    {
        std::map<wxString, std::vector<const FOOTPRINT*>> byRef;
        std::set<KIID_PATH>                               paths;

        for( const FOOTPRINT* fp : b->Footprints() )
        {
            byRef[fp->GetReference().Upper()].push_back( fp );
            paths.insert( fp->GetPath() );
        }

        for( unsigned i = 0; i < netlist.GetCount(); ++i )
        {
            COMPONENT* comp = netlist.GetComponent( i );
            bool       linked = false;

            for( const KIID& uuid : comp->GetKIIDs() )
            {
                KIID_PATH path = comp->GetPath();
                path.push_back( uuid );
                linked = linked || paths.count( path );
            }

            auto same = byRef.find( comp->GetReference().Upper() );

            if( linked || same == byRef.end() || comp->GetProperties().count( wxT( "exclude_from_board" ) ) )
                continue;

            const FOOTPRINT* other = same->second.front();
            wxString         msg = wxString::Format(
                    wxS( "%s is already on the board, %s: the sync %s a second %s (the BOM and the "
                         "placement file would list it twice). Delete or renumber the board's one "
                         "first (delete_footprints, or pcb_set_fields {\"%s\": {\"Reference\": \"...\"}}), "
                         "or delete_extra if it should go" ),
                    comp->GetReference(),
                    other->GetPath().empty() ? wxS( "placed by hand (not from the schematic)" )
                                             : wxS( "from another symbol" ),
                    aCtx.Request.dry_run() ? wxS( "would add" ) : wxS( "adds" ), comp->GetReference(),
                    comp->GetReference() );
            reporter.Report( msg, RPT_SEVERITY_WARNING );
            ownWarnings++;
        }
    }

    // What the board is before, for the agent's undo (the updater's own commit goes into the
    // editor's undo only; headless there is none)
    std::map<KIID, FP_SNAPSHOT> fpsBefore;
    std::map<KIID, wxString>    netsBefore;
    std::set<wxString>          netNamesBefore;

    auto netName = []( const BOARD_CONNECTED_ITEM* aItem )
    {
        return aItem->GetNetCode() > 0 ? aItem->GetNetname() : wxString();
    };

    if( !aCtx.Request.dry_run() )
    {
        for( const FOOTPRINT* fp : b->Footprints() )
            fpsBefore.emplace( fp->m_Uuid, copyOf( fp ) );

        for( const PCB_TRACK* t : b->Tracks() )
            netsBefore[t->m_Uuid] = netName( t );

        for( const ZONE* z : b->Zones() )
            netsBefore[z->m_Uuid] = netName( z );

        for( const NETINFO_ITEM* net : b->GetNetInfo() )
            netNamesBefore.insert( net->GetNetname() );
    }

    bool ok = updater->UpdateNetlist( netlist );

    SyncFromSchematicResponse out;
    out.set_from_editor( fromEditor );

    // update_changed: footprints the library has otherwise now (an edited lcsc.pretty footprint,
    // a library update): reloaded in place the way Update Footprints from Library does, keeping
    // place, side, lock, the fields (text and layout), attributes and pad nets
    if( ok && aCtx.Request.update_changed() && aCtx.Request.dry_run() )
        updateChangedFootprints( true, out );

    // a dry run of a footprint swap: the new footprint in the old one's place (as the swap puts
    // it: pads matched, side, nets from the netlist), parented to the board but not on it, against
    // the copper around it with the old one left out. Nothing on the board, its undo or the
    // editor's view changes; a short shows here, before the swap
    if( ok && aCtx.Request.dry_run() && aCtx.Request.update_footprints() )
    {
        std::vector<std::unique_ptr<FOOTPRINT>> trial;
        std::vector<const FOOTPRINT*>           old;

        for( unsigned i = 0; i < netlist.GetCount(); ++i )
        {
            COMPONENT* comp = netlist.GetComponent( i );

            if( comp->GetFPID().empty() || comp->GetProperties().count( wxT( "exclude_from_board" ) ) )
                continue;

            FOOTPRINT* was = nullptr;

            for( FOOTPRINT* fp : b->Footprints() )
            {
                for( const KIID& uuid : comp->GetKIIDs() )
                {
                    KIID_PATH path = comp->GetPath();
                    path.push_back( uuid );

                    if( fp->GetPath() == path )
                        was = fp;
                }
            }

            if( !was || was->IsLocked() || was->GetFPID() == comp->GetFPID() )
                continue;

            std::unique_ptr<FOOTPRINT> now( LoadFootprintFromProject( b, comp->GetFPID() ) );

            if( !now )
                continue;

            now->FixUpPadsForBoard( b );
            now->SetParent( b );
            now->SetReference( comp->GetReference() );

            VECTOR2I  pos = was->GetPosition();
            EDA_ANGLE angle = was->GetOrientation();
            VECTOR2I  shift( 0, 0 );
            EDA_ANGLE turn = ANGLE_0;

            if( ComputeFootprintShift( *was, *now, shift, turn ) )
            {
                pos += shift;
                angle += turn;
            }

            now->SetPosition( pos );

            if( now->GetLayer() != was->GetLayer() )
                now->Flip( now->GetPosition(), FLIP_DIRECTION::LEFT_RIGHT );

            if( now->GetOrientation() != angle )
                now->SetOrientation( angle );

            for( PAD* pad : now->Pads() )
            {
                const COMPONENT_NET& net = comp->GetNet( pad->GetNumber() );
                NETINFO_ITEM*        ni = net.IsValid() ? b->FindNet( net.GetNetName() ) : nullptr;
                pad->SetNetCode( ni ? ni->GetNetCode() : 0, true );
            }

            old.push_back( was );
            out.add_drc_tried( comp->GetReference().ToStdString() );
            trial.push_back( std::move( now ) );
        }

        if( !trial.empty() )
        {
            std::vector<FOOTPRINT*> fps;
            std::set<std::string>   trialIds;   // the trial's ids name nothing on the board

            for( const std::unique_ptr<FOOTPRINT>& fp : trial )
            {
                fps.push_back( fp.get() );
                trialIds.insert( fp->m_Uuid.AsStdString() );

                for( const PAD* pad : fp->Pads() )
                    trialIds.insert( pad->m_Uuid.AsStdString() );
            }

            for( DrcViolation& v : kicadd::RunLocalDrc( b, fps, old ) )
            {
                if( trialIds.count( v.a_id() ) )
                    v.clear_a_id();

                if( trialIds.count( v.b_id() ) )
                    v.clear_b_id();

                *out.add_drc() = std::move( v );
            }
        }
    }

    if( !aCtx.Request.dry_run() && ok )
    {
        m_context->OnNetlistChanged( *updater );

        if( aCtx.Request.update_changed() )
            updateChangedFootprints( false, out );

        for( FOOTPRINT* fp : updater->GetAddedFootprints() )
            out.add_new_refs( fp->GetReference().ToStdString() );

        HISTORY_ENTRY entry;
        entry.label = "sync_pcb";

        for( const FOOTPRINT* fp : b->Footprints() )
        {
            auto it = fpsBefore.find( fp->m_Uuid );

            if( it == fpsBefore.end() )
            {
                entry.added.push_back( copyOf( fp ) );
            }
            else
            {
                if( !matches( fp, it->second ) )
                    entry.replaced.emplace_back( std::move( it->second ), copyOf( fp ) );

                fpsBefore.erase( it );
            }
        }

        for( auto& [id, snap] : fpsBefore )   // the ones it deleted (delete_extra)
            entry.removed.push_back( std::move( snap ) );

        // a footprint swapped (update_footprints): a new one in the old one's place (a new
        // UUID: removed + added) or the same one with another library footprint (replaced);
        // said as such, with whether it turned or moved (another anchor or orientation)
        std::vector<std::pair<const FP_SNAPSHOT*, const FP_SNAPSHOT*>> swaps;

        for( const FP_SNAPSHOT& gone : entry.removed )
        {
            for( const FP_SNAPSHOT& now : entry.added )
            {
                if( now.fp->GetReference() == gone.fp->GetReference() )
                    swaps.emplace_back( &gone, &now );
            }
        }

        for( const auto& [was, is] : entry.replaced )
        {
            if( was.fp->GetFPID() != is.fp->GetFPID() )
                swaps.emplace_back( &was, &is );
        }

        for( const auto& [goneP, nowP] : swaps )
        {
            const FP_SNAPSHOT& gone = *goneP;
            const FP_SNAPSHOT& now = *nowP;
            {

                std::string s = gone.fp->GetReference().ToStdString() + " " + gone.fp->GetFPID().Format().wx_str().ToStdString()
                                + " -> " + now.fp->GetFPID().Format().wx_str().ToStdString();
                const double turned = ( now.fp->GetOrientation() - gone.fp->GetOrientation() ).Normalize180().AsDegrees();
                const double moved = ( VECTOR2D( now.fp->GetPosition() ) - VECTOR2D( gone.fp->GetPosition() ) ).EuclideanNorm() / 1e6;

                if( std::fabs( turned ) > 0.05 || moved > 0.001 || now.fp->IsFlipped() != gone.fp->IsFlipped() )
                {
                    char buf[160];
                    std::snprintf( buf, sizeof buf, " (now turned %+.0f deg, anchor moved %.2f mm%s: check its place)", turned, moved,
                                   now.fp->IsFlipped() != gone.fp->IsFlipped() ? ", on the other side" : "" );
                    s += buf;
                }

                out.add_swapped( s );
            }
        }

        // the swapped parts against the copper around them: a smaller footprint under a track
        // that ran between the old pads shorts it (said here, not only at the next DRC)
        {
            std::vector<FOOTPRINT*> swappedNow;

            for( const auto& [goneP, nowP] : swaps )
            {
                if( FOOTPRINT* fp = b->FindFootprintByReference( nowP->fp->GetReference() ) )
                    swappedNow.push_back( fp );
            }

            if( !swappedNow.empty() )
            {
                for( DrcViolation& v : kicadd::RunLocalDrc( b, swappedNow ) )
                    *out.add_drc() = std::move( v );
            }
        }

        auto netMoved = [&]( const BOARD_CONNECTED_ITEM* aItem )
        {
            auto it = netsBefore.find( aItem->m_Uuid );

            if( it != netsBefore.end() && it->second != netName( aItem ) )
                entry.netChanges.push_back( { aItem->m_Uuid, it->second, netName( aItem ) } );
        };

        for( const PCB_TRACK* t : b->Tracks() )
            netMoved( t );

        for( const ZONE* z : b->Zones() )
            netMoved( z );

        for( const NETINFO_ITEM* net : b->GetNetInfo() )
        {
            if( !netNamesBefore.count( net->GetNetname() ) )
                entry.netsCreated.push_back( net->GetNetname() );
        }

        if( !entry.added.empty() || !entry.removed.empty() || !entry.replaced.empty() || !entry.netChanges.empty()
            || !entry.netsCreated.empty() )
        {
            out.set_history_label( entry.label );
            record( std::move( entry ) );
        }
    }

    // KiCad's updater counts a swap as a new footprint; a dry run has no swapped list yet: its
    // "Change R1 footprint from ..." lines
    int dryRunSwaps = 0;

    if( aCtx.Request.dry_run() )
    {
        wxStringTokenizer lines( reporter.GetMessages(), wxS( "\n" ) );

        while( lines.HasMoreTokens() )
        {
            wxString line = lines.GetNextToken();

            if( line.StartsWith( wxS( "Change " ) ) && line.Contains( wxS( " footprint from " ) ) )
                dryRunSwaps++;
        }
    }

    out.set_added( std::max( 0, updater->GetNewFootprintCount() - out.swapped_size() - dryRunSwaps ) );
    out.set_errors( updater->GetErrorCount() );
    out.set_warnings( updater->GetWarningCount() + ownWarnings );
    out.set_report( reporter.GetMessages().ToStdString( wxConvUTF8 ) );
    out.set_footprints( (int) b->Footprints().size() );
    out.set_nets( (int) b->GetNetCount() - 1 );
    return out;
}


HANDLER_RESULT<AutoPlaceResponse> KICADD_HANDLER_PCB::handleAutoPlace( const HANDLER_CONTEXT<AutoPlace>& aCtx )
{
    namespace ap = kicadd::autoplace;

    if( auto err = busy() )
        return tl::unexpected( *err );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    SHAPE_POLY_SET outline;

    if( !b->GetBoardPolygonOutlines( outline, false ) || outline.OutlineCount() == 0 )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                          "the board has no closed outline on Edge.Cuts to place into"
                                                  + edgeCutsInFootprints( *b ) ) );

    const AutoPlace&      req = aCtx.Request;
    AutoPlaceResponse     out;
    std::set<wxString>    asked, fixed;

    for( const std::string& r : req.refs() )
        asked.insert( wxString::FromUTF8( r ) );

    for( const std::string& r : req.fixed() )
        fixed.insert( wxString::FromUTF8( r ) );

    for( const wxString& r : asked )
    {
        if( !b->FindFootprintByReference( r ) )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no footprint " + r.ToStdString() ) );
    }

    // The model: every footprint, with its courtyard (or body) and its pads' nets
    std::vector<ap::PART>   parts;
    std::vector<FOOTPRINT*> fps;
    std::map<int, int>      netIndex;

    // on the board already (not a newcomer): its box inside the outline, or all its pads (a
    // connector placed over the edge on purpose, a USB-C's shell out past it)
    auto inside = [&]( FOOTPRINT* fp )
    {
        BOX2I box = fp->GetBoundingBox( false );

        if( outline.Contains( box.GetOrigin() ) && outline.Contains( box.GetEnd() )
            && outline.Contains( VECTOR2I( box.GetRight(), box.GetTop() ) )
            && outline.Contains( VECTOR2I( box.GetLeft(), box.GetBottom() ) ) )
            return true;

        return !fp->Pads().empty()
               && std::all_of( fp->Pads().begin(), fp->Pads().end(), [&]( PAD* p ) { return outline.Contains( p->GetPosition() ); } );
    };

    std::vector<wxString> back;

    for( const std::string& g : req.back() )
        back.push_back( wxString::FromUTF8( g ) );

    if( ( !back.empty() || req.back_decaps() ) && b->GetCopperLayerCount() < 2 )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "a one-layer board has no bottom side to place on" ) );

    // at a right angle; one that is not stays where it is and is taken as it lies there
    auto squareOn = []( const FOOTPRINT* f )
    {
        const double quarter = f->GetOrientation().AsDegrees() / 90.0;
        return std::abs( quarter - std::round( quarter ) ) < 1e-6;
    };

    // A footprint's shape at rotation 0, relative to its anchor: courtyard (or body) and the
    // silkscreen on its side, each pad's position and copper.
    auto shapeOf = [&]( const FOOTPRINT* f, std::vector<VECTOR2I>& aOutline, std::vector<VECTOR2I>& aCopper,
                        std::vector<VECTOR2I>& aPadOffset, std::vector<BOX2I>& aPadBox )
    {
        const VECTOR2I  anchor = f->GetPosition();
        const EDA_ANGLE orient = squareOn( f ) ? f->GetOrientation() : ANGLE_0;
        const bool      flipped = f->IsFlipped();

        auto toLocal = [&]( const VECTOR2I& aWorld )
        {
            VECTOR2I p = aWorld - anchor;
            RotatePoint( p, -orient );
            return p;
        };

        auto corners = [&]( const BOX2I& aBox, std::vector<VECTOR2I>& aOut )
        {
            for( const VECTOR2I& c : { aBox.GetOrigin(), aBox.GetEnd(), VECTOR2I( aBox.GetRight(), aBox.GetTop() ),
                                       VECTOR2I( aBox.GetLeft(), aBox.GetBottom() ) } )
                aOut.push_back( toLocal( c ) );
        };

        const SHAPE_POLY_SET& crt = f->GetCourtyard( flipped ? B_CrtYd : F_CrtYd );

        if( crt.OutlineCount() > 0 )
        {
            for( auto it = crt.CIterate(); it; ++it )
                aOutline.push_back( toLocal( *it ) );
        }
        else
        {
            corners( f->GetBoundingBox( false ), aOutline );
        }

        // Silkscreen (outline, polarity marks, the visible reference) often sticks out of the
        // courtyard: keep it clear of the neighbours' silk too (DRC silk_clearance).
        auto addSilk = [&]( const BOARD_ITEM* aItem )
        {
            if( !aItem->IsOnLayer( flipped ? B_SilkS : F_SilkS ) )
                return;

            if( const PCB_TEXT* text = dynamic_cast<const PCB_TEXT*>( aItem ); text && !text->IsVisible() )
                return;

            corners( aItem->GetBoundingBox(), aOutline );
        };

        // the silkscreen: room for it unless asked not to (a dense board: courtyards only, as DRC)
        if( !req.no_silk_room() )
        {
            for( const BOARD_ITEM* item : f->GraphicalItems() )
                addSilk( item );

            for( const PCB_FIELD* field : f->GetFields() )
                addSilk( field );
        }

        for( const PAD* pad : f->Pads() )
        {
            aPadOffset.push_back( toLocal( pad->GetPosition() ) );

            std::vector<VECTOR2I> c;
            corners( pad->GetBoundingBox(), c );
            BOX2I box( c[0], VECTOR2I( 0, 0 ) );

            for( const VECTOR2I& v : c )
            {
                box.Merge( v );
                aCopper.push_back( v );
            }

            aPadBox.push_back( box );
        }
    };

    std::vector<std::string> keptHoles;     // mounting holes left where they are
    bool                     sidesChange = false;   // parts asked back to the top: the board as it is does not do

    for( FOOTPRINT* fp : b->Footprints() )
    {
        ap::PART  part;
        std::vector<VECTOR2I> padOffset;
        std::vector<BOX2I>    padBox;
        EDA_ANGLE orient = fp->GetOrientation();
        VECTOR2I  anchor = fp->GetPosition();
        double    quarter = orient.AsDegrees() / 90.0;
        bool      square = squareOn( fp );

        part.ref = fp->GetReference().ToStdString();
        part.pos = anchor;
        part.rot = square ? ( ( (int) std::lround( quarter ) % 4 ) + 4 ) % 4 : 0;

        bool wanted = !asked.empty() ? asked.count( fp->GetReference() ) > 0
                                     : ( req.all() || !inside( fp ) );

        // A mounting hole (board_outline's, KiCad's MountingHole_*, or only unplated holes)
        // stays where the outline put it unless refs names it: by the corner its box may reach
        // past a rounded edge, and moving it would not be what the board needs.
        const bool hole = fp->GetFPID().GetLibItemName().wx_str().Lower().StartsWith( wxS( "mountinghole" ) )
                          || ( !fp->Pads().empty()
                               && std::all_of( fp->Pads().begin(), fp->Pads().end(),
                                               []( PAD* p ) { return p->GetAttribute() == PAD_ATTRIB::NPTH; } ) );

        if( wanted && hole && asked.empty() && !fixed.count( fp->GetReference() ) )
        {
            wanted = false;
            keptHoles.push_back( fp->GetReference().ToStdString() );
        }

        part.movable = wanted && !fixed.count( fp->GetReference() );

        if( part.movable && ( fp->IsLocked() || !square ) )
        {
            part.movable = false;
            out.add_skipped( part.ref + ( fp->IsLocked() ? " (locked)" : " (not at a right angle)" ) );
        }

        part.back = fp->IsFlipped();
        shapeOf( fp, part.outline, part.copper, padOffset, padBox );

        // may go to the other side: its shape there, from a flipped copy (the same flip as
        // applying it does)
        bool backAsked = std::any_of( back.begin(), back.end(),
                                  [&]( const wxString& g ) { return fp->GetReference().Matches( g ); } );
        bool smd = std::none_of( fp->Pads().begin(), fp->Pads().end(), []( PAD* p ) { return p->HasHole(); } );
        // back_decaps: a capacitor (reference C<n>) of 2-3 pads; a button, a pull resistor or an
        // LED at an IC pin stays on top
        wxString letters;

        for( wxUniChar c : fp->GetReference() )
        {
            if( !wxIsalpha( c ) )
                break;

            letters += c;
        }

        bool small = fp->Pads().size() <= 3 && letters.Upper() == wxS( "C" );
        part.cap = small;
        static const std::set<wxString> connectors = { wxS( "J" ), wxS( "P" ), wxS( "CN" ), wxS( "CON" ), wxS( "X" ), wxS( "H" ),
                                                       wxS( "TP" ), wxS( "JP" ), wxS( "BT" ) };
        part.connector = connectors.count( letters.Upper() ) > 0;

        // sides asked for (back / back_decaps): a part on the bottom that neither names comes
        // to the top, rather than staying where an earlier placement left it
        if( part.movable && smd && part.back && ( !back.empty() || req.back_decaps() ) && !backAsked
            && !( req.back_decaps() && small ) )
        {
            std::unique_ptr<FOOTPRINT> copy( static_cast<FOOTPRINT*>( fp->Clone() ) );
            copy->Flip( copy->GetPosition(), FLIP_DIRECTION::LEFT_RIGHT );
            part.outline.clear();
            part.copper.clear();
            padOffset.clear();
            padBox.clear();
            shapeOf( copy.get(), part.outline, part.copper, padOffset, padBox );
            part.back = false;
            sidesChange = true;
        }
        else if( part.movable && smd && ( backAsked || ( req.back_decaps() && small ) ) )
        {
            std::unique_ptr<FOOTPRINT> copy( static_cast<FOOTPRINT*>( fp->Clone() ) );
            copy->Flip( copy->GetPosition(), FLIP_DIRECTION::LEFT_RIGHT );
            shapeOf( copy.get(), part.flipOutline, part.flipCopper, part.flipPadOffset, part.flipPadBox );
            part.canFlip = true;
            part.flipIfSatellite = !backAsked;
        }
        else if( backAsked && !smd )
        {
            out.add_skipped( part.ref + " (through-hole: stays on its side)" );
        }

        for( size_t k = 0; k < fp->Pads().size(); ++k )
        {
            PAD*    pad = fp->Pads()[k];
            ap::PAD p;
            p.offset = padOffset[k];
            p.box = padBox[k];

            if( pad->HasHole() )
            {
                part.tht = true;
                wxString src;

                if( std::optional<int> c = pad->GetLocalClearance( &src ) )
                    part.holeGap = std::max( part.holeGap, *c );
            }

            p.hole = pad->HasHole();
            p.power = pad->GetPinType().StartsWith( wxS( "power" ) );     // power_in, power_out

            if( pad->GetNetCode() > 0 )
            {
                auto [it, added] = netIndex.emplace( pad->GetNetCode(), (int) netIndex.size() );
                p.net = it->second;
            }

            part.pads.push_back( p );
        }

        parts.push_back( std::move( part ) );
        fps.push_back( fp );
    }

    if( !keptHoles.empty() )
    {
        // H1, H2 ... H10 in their order
        std::sort( keptHoles.begin(), keptHoles.end(), []( const std::string& x, const std::string& y )
                   { return x.size() != y.size() ? x.size() < y.size() : x < y; } );
        std::string list;

        for( const std::string& h : keptHoles )
            list += ( list.empty() ? "" : ", " ) + h;

        out.add_skipped( list + " (mounting holes: name them in refs to move them)" );
    }

    ap::OPTIONS opt;

    // Functional blocks kept together: asked for, else the footprints' Block field (from the
    // symbol, sch_add_part block), or the schematic sheets when asked. Sheets are not the default:
    // on the demo boards they are rarely the blocks a layout keeps apart, and pulling them
    // together cost 10-35% wire length.
    std::map<std::string, int> groupIndex;
    std::string                groupSource;

    std::vector<std::string> blockOf( parts.size() );   // for region rules on a block

    auto assign = [&]( size_t aPart, const std::string& aName )
    {
        blockOf[aPart] = aName;
        auto [it, added] = groupIndex.emplace( aName, (int) groupIndex.size() );
        parts[aPart].group = it->second;
    };

    if( !req.no_groups() && req.groups_size() > 0 )
    {
        groupSource = "request";

        for( const kicadd::board::PartGroup& g : req.groups() )
        {
            for( const std::string& r : g.refs() )
            {
                auto it = std::find_if( parts.begin(), parts.end(), [&]( const ap::PART& p ) { return p.ref == r; } );

                if( it == parts.end() )
                    return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                                      "groups: no footprint " + r ) );

                assign( it - parts.begin(), g.name() );
            }
        }
    }
    else if( !req.no_groups() && req.groups_from_sheets() )
    {
        groupSource = "sheets";

        for( size_t i = 0; i < fps.size(); ++i )
        {
            KIID_PATH path = fps[i]->GetPath();

            if( path.empty() )
                continue;

            path.pop_back();
            assign( i, path.AsString().ToStdString() );
        }
    }
    else if( !req.no_groups() )
    {
        groupSource = "Block field";

        for( size_t i = 0; i < fps.size(); ++i )
        {
            if( const PCB_FIELD* f = fps[i]->GetField( wxS( "Block" ) ); f && !f->GetText().IsEmpty() )
                assign( i, f->GetText().ToStdString( wxConvUTF8 ) );
        }
    }

    if( req.group_weight() > 0 )
        opt.groupWeight = req.group_weight();

    if( groupIndex.size() >= 2 )
    {
        opt.groups = (int) groupIndex.size();
    }
    else
    {
        for( ap::PART& p : parts )
            p.group = -1;
    }

    // given, 0 included (a dense board placed by hand); unset: the defaults
    if( req.has_spacing() )
        opt.spacing = (int) std::max<int64_t>( 0, req.spacing() );

    if( req.has_edge() )
        opt.edge = (int) std::max<int64_t>( 0, req.edge() );

    opt.rotate = !req.no_rotate();
    opt.backSatellites = req.back_decaps();

    // The agent's rules: refs may be patterns ("J*"); each must match something
    auto matching = [&]( const std::string& aPattern, std::vector<int>& aOut ) -> bool
    {
        // (this pattern's own matches: aOut may have others' already, and a second name that is
        // not there was taken for one that is, beta.25)
        wxString     pat = wxString::FromUTF8( aPattern );
        const size_t before = aOut.size();

        for( size_t i = 0; i < fps.size(); ++i )
        {
            if( fps[i]->GetReference().Matches( pat ) )
                aOut.push_back( (int) i );
        }

        return aOut.size() > before;
    };

    auto bad = [&]( const std::string& aMsg ) { return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, aMsg ) ); };

    std::map<std::string, std::string> overhangHow;

    for( const kicadd::board::EdgeRule& r : req.edge_rules() )
    {
        static const std::map<std::string, int> sides = { { "left", ap::EDGE_LEFT },   { "right", ap::EDGE_RIGHT },
                                                          { "top", ap::EDGE_TOP },     { "bottom", ap::EDGE_BOTTOM },
                                                          { "any", ap::EDGE_ANY } };
        std::vector<int> hit;
        auto             side = sides.find( r.side() );

        if( side == sides.end() )
            return bad( "edge rule " + r.ref() + ": side is left, right, top, bottom or any" );

        if( !matching( r.ref(), hit ) )
            return bad( "edge rule: no footprint " + r.ref() );

        for( int i : hit )
        {
            parts[i].edgeSide = side->second;
            parts[i].along = r.along();

            if( r.inside() || r.along() )
                continue;

            // a connector: its opening over the edge
            std::optional<double> given;

            if( r.has_overhang() )
                given = r.overhang();

            kicadd::mouth::MOUTH m = kicadd::mouth::Find( *fps[i], given );
            const std::string&   ref = parts[i].ref;

            if( m.side < 0 )
            {
                // said either way: without it the part reads as a connector turned on purpose
                out.add_edge_notes( ref + ": no opening found (no PCB Edge line; neither its courtyard nor its 3D "
                                    "model reaches well past its pads on one side): placed inside the edge like any "
                                    "part, not turned to open over it; give rotation if it is a connector"
                                    + std::string( given ? " (overhang not used)" : "" ) );

                continue;
            }

            if( !m.error.empty() )
            {
                out.add_edge_notes( ref + ": " + m.error + ": kept inside the edge (a smaller overhang, or inside=true)" );
                continue;
            }

            parts[i].overhang = true;
            parts[i].mouth = m.side;
            parts[i].edgeLine = m.edgeLine;

            // flush, but no pad nearer the edge than the board's rule: a courtyard ends 0.25 mm past
            // the pads, the rule is often 0.3
            const int  pads = m.copper + board()->GetDesignSettings().m_CopperEdgeClearance;
            const bool heldBack = !m.marked && !given && pads > m.edgeLine;

            if( heldBack )
                parts[i].edgeLine = pads;

            char buf[260];
            const double over = ( m.front - m.edgeLine ) / 1e6;

            if( m.marked )
                std::snprintf( buf, sizeof( buf ), "%.2f mm over it (the footprint's PCB Edge line)", over );
            else if( given )
                std::snprintf( buf, sizeof( buf ), "%.2f mm over it (overhang given)%s", over,
                               m.byPads ? "; the way it opens is a guess from its pads: look at it in 3D" : "" );
            else if( m.byPads )
                std::snprintf( buf, sizeof( buf ), "its courtyard flush with it (the way it opens is a guess from its pads, "
                                                   "mounting pads at the front: look at it in 3D and at its silkscreen; "
                                                   "overhang=<mm> to go further)" );
            else if( m.byModel )
                std::snprintf( buf, sizeof( buf ), "its courtyard flush with it (the mouth taken from its 3D model: "
                                                   "the body well past the pads that way; check the datasheet; "
                                                   "overhang=<mm> to go further)" );
            else
                std::snprintf( buf, sizeof( buf ), "its courtyard flush with it (no edge line in the footprint; "
                                                   "overhang=<mm> to go further)" );

            overhangHow[ref] = buf;

            if( heldBack )
            {
                std::snprintf( buf, sizeof( buf ), "; %.2f mm back from there, for its pads' clearance to the edge",
                               ( pads - m.edgeLine ) / 1e6 );
                overhangHow[ref] += buf;
            }
        }
    }

    for( const kicadd::board::RegionRule& r : req.region_rules() )
    {
        std::vector<int> hit;

        if( r.ref().rfind( "block:", 0 ) == 0 )
        {
            // every part of a functional block (as the groups name them)
            const std::string name = r.ref().substr( 6 );
            std::set<std::string> names;

            for( size_t i = 0; i < blockOf.size(); ++i )
            {
                if( blockOf[i] == name )
                    hit.push_back( (int) i );
                else if( !blockOf[i].empty() )
                    names.insert( blockOf[i] );
            }

            if( hit.empty() )
            {
                std::string known;

                for( const std::string& n : names )
                    known += ( known.empty() ? "" : ", " ) + n;

                return bad( "region rule: no block \"" + name + "\" ("
                            + ( known.empty() ? std::string( "no blocks: a Block field, or groups" ) : "blocks: " + known ) + ")" );
            }
        }
        else if( !matching( r.ref(), hit ) )
        {
            return bad( "region rule: no footprint " + r.ref() );
        }

        BOX2I box( VECTOR2I( (int) std::min( r.min().x(), r.max().x() ), (int) std::min( r.min().y(), r.max().y() ) ),
                   VECTOR2I( (int) std::abs( r.max().x() - r.min().x() ), (int) std::abs( r.max().y() - r.min().y() ) ) );

        for( int i : hit )
        {
            parts[i].hasRegion = true;
            parts[i].region = box;
        }
    }

    for( const kicadd::board::RotationRule& r : req.rotation_rules() )
    {
        std::vector<int> hit;
        int              deg = ( ( r.degrees() % 360 ) + 360 ) % 360;

        if( deg % 90 )
            return bad( "rotation rule " + r.ref() + ": 0, 90, 180 or 270" );

        if( !matching( r.ref(), hit ) )
            return bad( "rotation rule: no footprint " + r.ref() );

        for( int i : hit )
        {
            const ap::PART& p = parts[i];

            if( p.overhang && p.edgeSide != ap::EDGE_ANY && ap::MouthAt( p.mouth, deg / 90 ) != p.edgeSide )
                return bad( "rotation rule " + r.ref() + ": at " + std::to_string( deg ) + " degrees " + p.ref
                            + " opens to the " + kicadd::mouth::SideName( ap::MouthAt( p.mouth, deg / 90 ) )
                            + ", away from its edge (leave the rotation free, or inside=true in its edge rule)" );

            parts[i].fixedRot = deg / 90;
        }
    }

    for( const kicadd::board::NearRule& r : req.near_rules() )
    {
        ap::NEAR_RULE rule;
        std::string   missing;     // pins that are not there
        rule.maxDist = (int) std::max<int64_t>( 0, r.max_distance() );

        bool pinned = false;

        for( const std::string& ref : r.refs() )
        {
            const size_t first = rule.parts.size();
            rule.label += ( rule.label.empty() ? "" : " " ) + ref;

            if( matching( ref, rule.parts ) )
            {
                rule.pins.resize( rule.parts.size() );

                for( size_t k = first; k < rule.parts.size(); ++k )
                    rule.names.push_back( parts[rule.parts[k]].ref );

                continue;
            }

            // "U1.17": the part's pad(s) of that number
            const size_t     dot = ref.rfind( '.' );
            std::vector<int> part;

            if( dot == std::string::npos || !matching( ref.substr( 0, dot ), part ) )
                return bad( "near rule: no footprint " + ref );

            if( part.size() > 1 )
                return bad( "near rule: " + ref + ": a pin of one part (" + ref.substr( 0, dot ) + " is " + std::to_string( part.size() ) + ")" );

            const wxString   number = wxString::FromUTF8( ref.substr( dot + 1 ) );
            std::vector<int> pads;

            for( size_t k = 0; k < fps[part[0]]->Pads().size(); ++k )
            {
                if( !number.IsEmpty() && fps[part[0]]->Pads()[k]->GetNumber() == number )
                    pads.push_back( (int) k );
            }

            rule.parts.push_back( part[0] );
            rule.pins.push_back( {} );
            rule.names.push_back( ref );

            if( pads.empty() )
                missing += ( missing.empty() ? "" : ", " ) + ref;

            rule.pins.back() = std::move( pads );
            pinned = true;
        }

        // the pins of the rule's ICs that the part k (all of the small ones: -1) could be meant for
        auto pinsOnNetsOf = [&]( const ap::NEAR_RULE& aRule, size_t aPart ) -> std::string
        {
            std::string list;

            for( size_t o = 0; o < aRule.parts.size(); ++o )
            {
                if( o == aPart || aRule.names[o].find( '.' ) == std::string::npos )
                    continue;

                const int   j = aRule.parts[o];
                std::set<wxString> seen;

                for( size_t p = 0; p < parts[j].pads.size() && seen.size() < 12; ++p )
                {
                    const int net = parts[j].pads[p].net;
                    bool      common = false;

                    for( size_t k = 0; k < aRule.parts.size(); ++k )
                    {
                        if( aRule.parts[k] == j || ( aPart != (size_t) -1 && k != aPart ) )
                            continue;

                        for( const ap::PAD& q : parts[aRule.parts[k]].pads )
                            common = common || ( net >= 0 && q.net == net );
                    }

                    const PAD* pad = fps[j]->Pads()[p];

                    if( common && !pad->GetNumber().IsEmpty() && seen.insert( pad->GetNumber() ).second )
                        list += ( list.empty() ? "" : ", " ) + parts[j].ref + "." + pad->GetNumber().ToStdString( wxConvUTF8 ) + " ("
                                + pad->GetNetname().ToStdString( wxConvUTF8 ) + ")";
                }
            }

            return list.empty() ? "" : "; pins on its nets: " + list;
        };

        if( !missing.empty() )
            return bad( "near rule: no pad " + missing + pinsOnNetsOf( rule, (size_t) -1 ) );

        if( rule.parts.size() < 2 )
            return bad( "near rule " + rule.label + ": two parts or more" );

        // a pin with a part that has no pad on its net: most likely the wrong pin
        if( pinned )
        {
            auto netName = [&]( int aNet )
            {
                for( const auto& [code, n] : netIndex )
                {
                    if( n == aNet )
                        return b->FindNet( code )->GetNetname().ToStdString( wxConvUTF8 );
                }

                return std::string( "no net" );
            };

            for( size_t k = 0; k < rule.parts.size(); ++k )
            {
                if( !rule.pins[k].empty() )
                    continue;

                std::string pins;
                bool        shares = false;

                for( size_t o = 0; o < rule.parts.size(); ++o )
                {
                    if( rule.pins[o].empty() )
                        continue;

                    const int net = parts[rule.parts[o]].pads[rule.pins[o].front()].net;
                    pins += ( pins.empty() ? "" : ", " ) + rule.names[o] + " is on " + netName( net );

                    for( const ap::PAD& p : parts[rule.parts[k]].pads )
                        shares = shares || ( net >= 0 && p.net == net );
                }

                if( !shares )
                {
                    std::set<std::string> own;

                    for( const ap::PAD& p : parts[rule.parts[k]].pads )
                        own.insert( netName( p.net ) );

                    std::string list;

                    for( const std::string& n : own )
                        list += ( list.empty() ? "" : ", " ) + n;

                    return bad( "near rule " + rule.label + ": " + pins + ", but " + parts[rule.parts[k]].ref + " has no pad there (its nets: "
                                + list + ")" + pinsOnNetsOf( rule, k ) );
                }
            }
        }
        else
        {
            rule.pins.clear();
        }

        opt.nearRules.push_back( std::move( rule ) );
    }
    opt.measureOnly = req.measure_only();

    // the ground nets, for the decoupling capacitors
    opt.ground.assign( netIndex.size(), 0 );

    for( const auto& [code, n] : netIndex )
    {
        static const std::regex gnd( R"(^([ADPS]?GND.*|.*[_-]GND|GND.*|VSS.*|EARTH|0V)$)", std::regex::icase );
        const std::string       name = b->FindNet( code )->GetNetname().ToStdString( wxConvUTF8 );
        const size_t            slash = name.rfind( '/' );
        opt.ground[n] = std::regex_match( slash == std::string::npos ? name : name.substr( slash + 1 ), gnd );
    }

    if( const char* seed = getenv( "KICADD_AP_SEED" ) )     // benchmarks only
        opt.seed = atoi( seed );

    // Board items the parts must keep clear of: copper drawings and text, tracks, vias (grown
    // by the default clearance), keep-outs that forbid footprints.
    {
        int clearance = b->GetDesignSettings().m_MinClearance;

        if( std::shared_ptr<NETCLASS> nc = b->GetDesignSettings().m_NetSettings->GetDefaultNetclass() )
            clearance = std::max( clearance, nc->GetClearance() );

        // which sides an item's copper is on: SMD pads meet their own side's only
        auto sides = []( const LSET& aLayers )
        {
            int m = 0;

            if( aLayers.test( F_Cu ) )
                m |= ap::OBST_FRONT;

            if( aLayers.test( B_Cu ) )
                m |= ap::OBST_BACK;

            if( ( aLayers & LSET::InternalCuMask() ).any() )
                m |= ap::OBST_INNER;

            return m;
        };

        int obstacleNet = -1;   // the placer's index of the net of what is added now (tracks)

        auto add = [&]( const BOX2I& aBox, int aSides )
        {
            opt.obstacles.push_back( aBox );
            opt.obstacleLayers.push_back( aSides );
            opt.obstacleNet.push_back( obstacleNet );
        };

        for( BOARD_ITEM* item : b->Drawings() )
        {
            if( ( item->GetLayerSet() & LSET::AllCuMask() ).any() )
            {
                BOX2I box = item->GetBoundingBox();
                box.Inflate( clearance );
                add( box, sides( item->GetLayerSet() ) );
            }
        }

        // A diagonal track's bounding box covers far more than the track: cover it with a row
        // of small boxes instead (arcs: along their polyline). Still never less than the track.
        auto addLine = [&]( const VECTOR2I& aA, const VECTOR2I& aB, int aHalf, int aSides )
        {
            const VECTOR2I d = aB - aA;

            int n = 1;

            if( d.x != 0 && d.y != 0 )
                n = std::clamp( (int) std::ceil( d.EuclideanNorm() / std::max( 2 * aHalf, 250000 ) ), 1, 256 );

            for( int k = 0; k < n; ++k )
            {
                VECTOR2I p0 = aA + VECTOR2I( (int64_t) d.x * k / n, (int64_t) d.y * k / n );
                VECTOR2I p1 = aA + VECTOR2I( (int64_t) d.x * ( k + 1 ) / n, (int64_t) d.y * ( k + 1 ) / n );
                BOX2I    box( p0 );
                box.Merge( p1 );
                box.Inflate( aHalf );
                add( box, aSides );
            }
        };

        for( PCB_TRACK* track : b->Tracks() )
        {
            auto ni = netIndex.find( track->GetNetCode() );
            obstacleNet = ni != netIndex.end() && track->GetNetCode() > 0 ? ni->second : -1;

            // a via goes through every layer between its ends: count it on all sides
            if( track->Type() == PCB_VIA_T )
            {
                BOX2I box = track->GetBoundingBox();
                box.Inflate( std::max( clearance, track->GetOwnClearance( track->GetLayer() ) ) );
                add( box, ap::OBST_FRONT | ap::OBST_BACK | ap::OBST_INNER | ap::OBST_PADS );
                continue;
            }

            // its own net class may ask for more than the default (POWER: 0.28 mm)
            const int half = track->GetWidth() / 2 + std::max( clearance, track->GetOwnClearance( track->GetLayer() ) );
            const int side = sides( track->GetLayerSet() ) | ap::OBST_PADS;

            if( track->Type() == PCB_ARC_T )
            {
                auto*                 arc = static_cast<PCB_ARC*>( track );
                const int             maxError = 10000;
                SHAPE_LINE_CHAIN      chain = SHAPE_ARC( arc->GetStart(), arc->GetMid(), arc->GetEnd(), 0 )
                                                 .ConvertToPolyline( maxError );

                for( int k = 0; k + 1 < chain.PointCount(); ++k )
                    addLine( chain.CPoint( k ), chain.CPoint( k + 1 ), half + maxError, side );
            }
            else
            {
                addLine( track->GetStart(), track->GetEnd(), half, side );
            }
        }

        obstacleNet = -1;

        for( ZONE* zone : b->Zones() )
        {
            if( zone->GetIsRuleArea() && zone->GetDoNotAllowFootprints() )
            {
                int m = sides( zone->GetLayerSet() );
                add( zone->GetBoundingBox(), ( m ? m : ( ap::OBST_FRONT | ap::OBST_BACK | ap::OBST_INNER ) ) | ap::OBST_AREA );
            }
        }
    }

    // room for one track beside each pad, from the board's tracks / vias (default class)
    {
        int width = b->GetDesignSettings().GetCurrentTrackWidth(), gap = b->GetDesignSettings().m_MinClearance;

        if( std::shared_ptr<NETCLASS> nc = b->GetDesignSettings().m_NetSettings->GetDefaultNetclass() )
        {
            width = std::max( width, nc->GetTrackWidth() );
            gap = std::max( gap, nc->GetClearance() );
        }

        opt.trackRoom = req.has_track_room() ? (int) std::max<int64_t>( 0, req.track_room() ) : width + gap;
        out.set_track_room( opt.trackRoom );

        // a fine-pitch IC (QFN / QFP / BGA: 16+ SMD pads, 0.65 mm pitch or less) keeps a ring
        // past its pads for its escape: 2 pitches and a track, so the decaps and their vias
        // leave the pins' way out free
        for( size_t i = 0; i < parts.size() && !( req.has_escape_room() && req.escape_room() <= 0 ); ++i )
        {
            std::vector<VECTOR2I> centres;

            for( const PAD* pad : fps[i]->Pads() )
                if( pad->GetAttribute() == PAD_ATTRIB::SMD )
                    centres.push_back( pad->GetPosition() );

            if( centres.size() < 16 )
                continue;

            double pitch = HUGE_VAL;

            for( size_t m = 0; m < centres.size(); ++m )
                for( size_t n = m + 1; n < centres.size(); ++n )
                    if( double d = ( VECTOR2D( centres[m] ) - VECTOR2D( centres[n] ) ).EuclideanNorm(); d > 1000 )
                        pitch = std::min( pitch, d );

            if( pitch > 0.65e6 )
                continue;

            parts[i].escape = req.has_escape_room() ? (int) req.escape_room() : (int) std::lround( 2 * pitch ) + width;
            char buf[96];
            std::snprintf( buf, sizeof( buf ), "%s %.2f mm (%.2f mm pitch)", parts[i].ref.c_str(),
                           parts[i].escape / 1e6, pitch / 1e6 );
            out.add_escape_rooms( buf );
        }
    }

    for( const PlaceKeepout& k : req.keepouts() )
    {
        BOX2I box( VECTOR2I( k.min().x(), k.min().y() ) );
        box.Merge( VECTOR2I( k.max().x(), k.max().y() ) );

        if( box.GetWidth() <= 0 || box.GetHeight() <= 0 )
            return bad( "keepout: [x0, y0, x1, y1] with x1 > x0 and y1 > y0" );

        int side = ap::OBST_FRONT | ap::OBST_BACK | ap::OBST_INNER;

        if( k.side() == "top" )
            side = ap::OBST_FRONT;
        else if( k.side() == "bottom" )
            side = ap::OBST_BACK;
        else if( !k.side().empty() && k.side() != "both" )
            return bad( "keepout side: top, bottom or both" );

        opt.obstacles.push_back( box );
        opt.obstacleLayers.push_back( side | ap::OBST_BODY );
        opt.obstacleNet.push_back( -1 );
    }

    // Pads must keep the hole clearance from the holes of through-hole parts, on both sides
    // (board rules may ask for much more than the courtyard gap)
    {
        BOARD_DESIGN_SETTINGS& bds = b->GetDesignSettings();
        int                    hole = bds.m_HoleClearance;

        if( bds.m_DRCEngine )
        {
            DRC_CONSTRAINT c;

            if( bds.m_DRCEngine->QueryWorstConstraint( HOLE_CLEARANCE_CONSTRAINT, c ) )
                hole = std::max( hole, c.Value().Min() );

            if( bds.m_DRCEngine->QueryWorstConstraint( PHYSICAL_HOLE_CLEARANCE_CONSTRAINT, c ) )
                hole = std::max( hole, c.Value().Min() );
        }

        opt.holeClearance = std::min( hole, 5000000 );
    }

    // a finer grid for small boards, a coarser one for big ones
    BOX2I area = outline.BBox();
    opt.grid = std::max( 100000, (int) ( std::max( area.GetWidth(), area.GetHeight() ) / 800 ) / 50000 * 50000 );

    // Improving is cut off after time_limit (the placement is legal from the start): fewer
    // cores make it much slower.
    opt.timeLimit = req.time_limit() > 0 ? req.time_limit() : req.time_limit() < 0 ? 0 : 10.0;
    opt.keepBetterStart = !req.force() && !req.measure_only() && !sidesChange;

    // Where the parts are now counts as a placement only without overlapping courtyards (the
    // real shapes: the placer's boxes are coarser than a hand placement)
    if( opt.keepBetterStart )
    {
        for( size_t i = 0; i < fps.size() && !opt.startOverlaps; ++i )
        {
            if( !parts[i].movable )
                continue;

            fps[i]->BuildCourtyardCaches();

            for( FOOTPRINT* other : b->Footprints() )
            {
                if( other == fps[i] || opt.startOverlaps )
                    continue;

                for( PCB_LAYER_ID layer : { F_CrtYd, B_CrtYd } )
                {
                    const SHAPE_POLY_SET& mine = fps[i]->GetCourtyard( layer );
                    const SHAPE_POLY_SET& theirs = other->GetCourtyard( layer );

                    if( mine.OutlineCount() == 0 || theirs.OutlineCount() == 0
                        || !mine.BBox().Intersects( theirs.BBox() ) )
                    {
                        continue;
                    }

                    SHAPE_POLY_SET common = mine.CloneDropTriangulation();
                    common.BooleanIntersection( theirs );

                    if( common.Area() > 0.01 * 1e12 )     // more than 0.01 mm² (touching is fine)
                    {
                        opt.startOverlaps = true;
                        break;
                    }
                }
            }
        }
    }

    auto job = std::make_unique<AUTOPLACE_JOB>();
    job->parts = std::move( parts );
    job->netCount = (int) netIndex.size();
    job->outline = outline;
    job->opt = opt;
    job->opt.progress = &job->progress;
    job->noSilkRoom = req.no_silk_room();
    job->measureOnly = req.measure_only();
    job->groupSource = groupSource;
    job->overhang = std::move( overhangHow );
    job->board = b;
    job->revision = feed() ? feed()->Revision() : 0;
    job->started = std::chrono::steady_clock::now();
    job->out = std::move( out );
    job->out.set_track_obstacles( (int) b->Tracks().size() );

    for( FOOTPRINT* fp : fps )
        job->ids.push_back( fp->m_Uuid );

    for( const ap::PART& p : job->parts )
        job->movable += p.movable ? 1 : 0;

    if( !req.background() )
    {
        runAutoPlace( *job );
        return finishAutoPlace( *job );
    }

    // In the background: the editor stays responsive. The placer works on its own copy of
    // the parts, never on the board; the result is applied on this thread when asked for
    // (AutoPlaceStatus), and only if the board hasn't changed meanwhile.
    AUTOPLACE_JOB* raw = job.get();
    job->worker = std::thread( [raw]() { runAutoPlace( *raw ); } );
    m_autoPlace = std::move( job );

    announce( wxString::Format( wxS( "Agent: auto-placing %d parts..." ), raw->movable ) );
    return autoPlaceRunning( *raw );
}


void KICADD_HANDLER_PCB::runAutoPlace( AUTOPLACE_JOB& aJob )
{
    aJob.result = kicadd::autoplace::Place( aJob.parts, aJob.netCount, aJob.outline, aJob.opt );
    aJob.seconds = std::chrono::duration<double>( std::chrono::steady_clock::now() - aJob.started ).count();
    aJob.done = true;
}


AutoPlaceResponse KICADD_HANDLER_PCB::autoPlaceRunning( const AUTOPLACE_JOB& aJob ) const
{
    AutoPlaceResponse r = aJob.out;
    r.set_running( true );
    r.set_seconds( std::chrono::duration<double>( std::chrono::steady_clock::now() - aJob.started ).count() );

    if( aJob.progress.improving )
        r.set_progress( "improving, " + std::to_string( aJob.progress.passes.load() ) + " pass(es) done" );
    else
        r.set_progress( "placing, " + std::to_string( aJob.progress.placed.load() ) + "/"
                        + std::to_string( aJob.movable ) + " parts" );

    return r;
}


void KICADD_HANDLER_PCB::stopAutoPlace()
{
    if( !m_autoPlace )
        return;

    m_autoPlace->progress.cancel = true;

    if( m_autoPlace->worker.joinable() )
        m_autoPlace->worker.join();

    m_autoPlace.reset();
}


HANDLER_RESULT<AutoPlaceResponse>
KICADD_HANDLER_PCB::handleAutoPlaceStatus( const HANDLER_CONTEXT<AutoPlaceStatus>& aCtx )
{
    if( !m_autoPlace )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no auto_place is running" ) );

    if( aCtx.Request.cancel() )
    {
        AutoPlaceResponse r = m_autoPlace->out;
        stopAutoPlace();
        r.set_cancelled( true );
        return r;
    }

    if( !m_autoPlace->done )
        return autoPlaceRunning( *m_autoPlace );

    // Done: apply it, unless the user is in the middle of something (asked again later)
    if( m_context && !m_context->CanAcceptApiCommands() )
    {
        return tl::unexpected( makeError( ApiStatusCode::AS_BUSY,
                                          "auto_place is done, but the user is in an interactive tool; "
                                          "ask again to apply it (or cancel)" ) );
    }

    m_autoPlace->worker.join();
    std::unique_ptr<AUTOPLACE_JOB> job = std::move( m_autoPlace );
    return finishAutoPlace( *job );
}


HANDLER_RESULT<AutoPlaceResponse> KICADD_HANDLER_PCB::finishAutoPlace( AUTOPLACE_JOB& aJob )
{
    namespace ap = kicadd::autoplace;

    AutoPlaceResponse& out = aJob.out;
    const ap::RESULT&  res = aJob.result;
    BOARD*             b = board();

    out.set_seconds( aJob.seconds );
    out.set_timed_out( res.timedOut );
    out.set_refine_passes( res.refinePasses );

    if( res.cancelled )
    {
        out.set_cancelled( true );
        return out;
    }

    // The positions are for the board as it was: anything changed since (the user moved a part,
    // routed, the board was replaced) and they may no longer fit.
    if( b != aJob.board || !feed() || feed()->Revision() != aJob.revision )
    {
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                          "the board changed while auto_place was running; nothing was "
                                          "moved, run it again" ) );
    }

    std::unordered_map<KIID, FOOTPRINT*> byId;

    for( FOOTPRINT* fp : b->Footprints() )
        byId[fp->m_Uuid] = fp;

    std::vector<ap::PART>&  parts = aJob.parts;
    std::vector<FOOTPRINT*> fps;

    for( const KIID& id : aJob.ids )
    {
        auto it = byId.find( id );

        if( it == byId.end() )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                              "a footprint went away while auto_place was running; run it again" ) );

        fps.push_back( it->second );
    }

    std::vector<FOOTPRINT*> targets;
    std::set<std::string>   unplaced( res.unplaced.begin(), res.unplaced.end() );
    std::map<FOOTPRINT*, size_t> index;

    for( size_t i = 0; i < parts.size(); ++i )
    {
        if( parts[i].movable && !unplaced.count( parts[i].ref ) && !aJob.measureOnly && !res.keptStart )
        {
            targets.push_back( fps[i] );
            index[fps[i]] = i;
            out.add_refs( parts[i].ref );
        }
    }

    HISTORY_ENTRY entry;

    for( const FOOTPRINT* fp : targets )
        entry.before.push_back( stateOf( fp, false, true ) );

    std::string label = "auto-place " + std::to_string( targets.size() ) + " part" + ( targets.size() == 1 ? "" : "s" );

    // the copper on the parts' pads stays where it is
    {
        std::set<const PCB_TRACK*>         attached;
        std::shared_ptr<CONNECTIVITY_DATA> conn = b->GetConnectivity();

        for( const FOOTPRINT* fp : targets )
            for( const PAD* pad : fp->Pads() )
                for( const PCB_TRACK* t : conn->GetConnectedTracks( pad ) )
                    attached.insert( t );

        out.set_tracks_left( (int) attached.size() );
    }

    applyFootprintEdit( targets,
                        [&]( FOOTPRINT* fp )
                        {
                            const ap::PART& p = parts[index[fp]];

                            // the other side: the same flip its shape there was taken with
                            if( p.back != fp->IsFlipped() )
                                fp->Flip( fp->GetPosition(), FLIP_DIRECTION::LEFT_RIGHT );

                            fp->SetOrientation( EDA_ANGLE( 90.0 * p.rot, DEGREES_T ) );
                            fp->SetPosition( p.pos );
                        },
                        wxString::FromUTF8( "Agent: " + label ), *out.mutable_edit() );

    notePairOrder( targets, *out.mutable_edit() );
    tightPads( b, targets, out );

    if( !targets.empty() )
    {
        for( const FOOTPRINT* fp : targets )
            entry.after.push_back( stateOf( fp, false, true ) );

        entry.label = label;
        out.mutable_edit()->set_history_label( label );
        record( std::move( entry ) );
    }

    out.set_moved( (int) targets.size() );
    out.set_kept_current( res.keptStart );

    int zones = 0;

    for( const ZONE* z : b->Zones() )
        zones += !z->GetIsRuleArea() && !z->IsTeardropArea();

    out.set_zones( zones );

    for( const std::string& r : res.unplaced )
        out.add_unplaced( r );

    for( const std::string& b : res.blocked )
        out.add_blocked( b );

    // why there was no room: the board's area against what the parts take, parts too big for it
    if( !res.unplaced.empty() )
    {
        SHAPE_POLY_SET inner = aJob.outline;
        inner.Inflate( -aJob.opt.edge, CORNER_STRATEGY::CHAMFER_ALL_CORNERS, ARC_HIGH_DEF );
        const BOX2I area = inner.BBox();
        double      need = 0, needFront = 0, needBack = 0;
        std::vector<std::string> tooBig;

        for( const ap::PART& p : parts )
        {
            if( p.outline.empty() )
                continue;

            BOX2I box( p.outline[0], VECTOR2I( 0, 0 ) );

            for( const VECTOR2I& v : p.outline )
                box.Merge( v );

            // what it takes: the parts to be placed (left out or not), and the fixed ones on the board
            // per side: an SMD part takes its own side, a through-hole one both
            if( p.movable || unplaced.count( p.ref ) || aJob.outline.Collide( box.Centre() + p.pos ) )
            {
                const double a = ( box.GetWidth() + aJob.opt.spacing ) / 1e6 * ( box.GetHeight() + aJob.opt.spacing ) / 1e6;
                need += a;

                if( p.tht || !p.back )
                    needFront += a;

                if( p.tht || p.back )
                    needBack += a;
            }

            const bool fits = ( box.GetWidth() <= area.GetWidth() && box.GetHeight() <= area.GetHeight() )
                              || ( box.GetHeight() <= area.GetWidth() && box.GetWidth() <= area.GetHeight() );

            if( unplaced.count( p.ref ) && !fits )
            {
                char buf[160];
                std::snprintf( buf, sizeof( buf ), "%s (%.1f x %.1f mm)", p.ref.c_str(), box.GetWidth() / 1e6,
                               box.GetHeight() / 1e6 );
                tooBig.push_back( buf );
            }
        }

        const double have = inner.Area() / 1e12;
        const double worst = std::max( needFront, needBack );
        char         buf[400];
        std::snprintf( buf, sizeof( buf ),
                       "the parts' courtyards with their spacing (%.2f mm) take %.0f mm^2 on the top, %.0f on the "
                       "bottom (through-hole parts on both); inside the outline (%.1f mm from the edge) each side "
                       "has %.0f mm^2",
                       aJob.opt.spacing / 1e6, needFront, needBack, aJob.opt.edge / 1e6, have );
        std::string note = buf;

        if( worst > 0.7 * have )
            note += worst > have ? ": too full on the " + std::string( needFront >= needBack ? "top" : "bottom" )
                                           + " (board_outline bigger, or parts to the other side: back=[...])"
                                 : ": tight (a placer fills ~70% at most; a bigger outline, a smaller spacing, or parts "
                                   "on the other side)";
        else
            note += ": the area would do; the spacing against parts placed closer by hand, rules, holes, tracks "
                    "or keep-outs block them (spacing smaller or 0, fewer rules, or delete_tracks)";

        if( !aJob.noSilkRoom )
            note += "; the parts' silkscreen (references, outlines) counts too (silk_room=false: courtyards only, as DRC; silk_tidy after)";

        if( !tooBig.empty() )
        {
            note += "; bigger than the board in any rotation:";

            for( const std::string& t : tooBig )
                note += " " + t;
        }

        out.set_room_note( note );
    }

    if( aJob.opt.groups > 0 )
    {
        out.set_groups( aJob.opt.groups );
        out.set_group_source( aJob.groupSource );
        out.set_mixed( res.mixed );
        out.set_mixed_before( res.mixedBefore );
    }

    for( const std::string& v : res.violations )
        out.add_rule_violations( v );

    // which pin each decoupling cap was placed for, worst first
    for( const ap::RESULT::DECAP& d : res.decaps )
    {
        DecapPin* p = out.add_decap_pins();
        p->set_cap( parts[d.cap].ref );
        p->set_pin( parts[d.ic].ref + "." + fps[d.ic]->Pads()[d.pad]->GetNumber().ToStdString( wxConvUTF8 ) );
        p->set_net( fps[d.ic]->Pads()[d.pad]->GetNetname().ToStdString( wxConvUTF8 ) );
        p->set_mm( d.dist );
        p->set_by_net_only( !d.typed );
    }

    // an edge rule's part kept inside: the edge it ended at and which way it lies there
    const BOX2I board = aJob.outline.BBox();

    for( const ap::PART& p : parts )
    {
        if( p.edgeSide < 0 || p.outline.empty() || unplaced.count( p.ref ) || aJob.overhang.count( p.ref ) || !p.movable )
            continue;

        BOX2I box( p.outline[0], VECTOR2I( 0, 0 ) );

        for( const VECTOR2I& v : p.outline )
            box.Merge( v );

        const bool   odd = p.rot & 1;
        const double w = odd ? box.GetHeight() : box.GetWidth(), h = odd ? box.GetWidth() : box.GetHeight();
        const double d[4] = { (double) p.pos.x - board.GetLeft(), (double) board.GetRight() - p.pos.x,
                              (double) p.pos.y - board.GetTop(), (double) board.GetBottom() - p.pos.y };
        const int    at = p.edgeSide < ap::EDGE_ANY ? p.edgeSide : (int) ( std::min_element( d, d + 4 ) - d );
        static const char* names[4] = { "left", "right", "top", "bottom" };
        const bool   vertical = at == ap::EDGE_LEFT || at == ap::EDGE_RIGHT;
        std::string  lie = std::abs( w - h ) < 1000 ? "square"
                           : ( vertical == ( h > w ) ) ? "its long side along it"
                                                       : "its long side across it (along=true turns it parallel)";

        out.add_edge_notes( p.ref + ": at the board's " + names[at] + " edge, rotation " + std::to_string( p.rot * 90 )
                            + ", " + lie );
    }

    for( const ap::PART& p : parts )
    {
        auto how = aJob.overhang.find( p.ref );

        if( how == aJob.overhang.end() || unplaced.count( p.ref ) )
            continue;

        out.add_edge_notes( p.ref + ": opens over the board's " + kicadd::mouth::SideName( ap::MouthAt( p.mouth, p.rot ) )
                            + " edge, " + how->second );
    }

    out.set_on_back( res.onBack );
    out.set_flipped( res.flipped );
    out.set_decaps( res.satellites );
    out.set_decap_before_mm( res.satBefore );
    out.set_decap_after_mm( res.satAfter );
    out.set_hpwl_before_mm( res.hpwlBefore );
    out.set_hpwl_after_mm( res.hpwlAfter );
    return out;
}


void KICADD_HANDLER_PCB::rulesChanged()
{
    m_context->SetContentModified();
    TOOL_MANAGER* mgr = m_context->GetToolManager();

    // as after Board Setup: the editor saves the project with the board, redraws clearances
    if( auto* frame = mgr ? dynamic_cast<PCB_BASE_EDIT_FRAME*>( mgr->GetToolHolder() ) : nullptr )
    {
        frame->Prj().IncrementNetclassesTicker();
        frame->OnModify();
        frame->GetCanvas()->Refresh();
    }
}


void KICADD_HANDLER_PCB::packRules( RulesResponse& aOut )
{
    BOARD*               b = board();
    kicadd::rules::STATE st = kicadd::rules::Capture( *b );
    std::map<wxString, int> nets;

    // A net in two classes has a composite one ("POWER,Power"): count it in each. KiCad also
    // adds Default to a composite to fill in the values a class leaves unset; that does not
    // make the net a Default net, so it counts there only when it is in no other class.
    for( NETINFO_ITEM* net : b->GetNetInfo() )
    {
        if( net->GetNetCode() <= 0 || !net->GetNetClass() )
            continue;

        bool inClass = false;

        for( const NETCLASS* nc : net->GetNetClass()->GetConstituentNetclasses() )
        {
            if( nc && nc->GetName() != NETCLASS::Default && st.classes.count( nc->GetName() ) )
            {
                nets[nc->GetName()]++;
                inClass = true;
            }
        }

        if( !inClass )
            nets[NETCLASS::Default]++;
    }

    auto mmOf = []( int aNm ) { return aNm / 1e6; };

    for( const auto& [name, c] : st.classes )
    {
        NetclassRule* r = aOut.add_classes();
        r->set_name( name.ToStdString() );

        if( c.clearance )     r->set_clearance( mmOf( *c.clearance ) );
        if( c.trackWidth )    r->set_track_width( mmOf( *c.trackWidth ) );
        if( c.viaDiameter )   r->set_via_diameter( mmOf( *c.viaDiameter ) );
        if( c.viaDrill )      r->set_via_drill( mmOf( *c.viaDrill ) );
        if( c.diffPairWidth ) r->set_diff_pair_width( mmOf( *c.diffPairWidth ) );
        if( c.diffPairGap )   r->set_diff_pair_gap( mmOf( *c.diffPairGap ) );

        r->set_nets( nets.count( name ) ? nets[name] : 0 );
    }

    for( const auto& [pattern, nc] : st.patterns )
    {
        NetclassAssign* a = aOut.add_patterns();
        a->set_pattern( pattern.ToStdString() );
        a->set_netclass( nc.ToStdString() );
    }

    BoardConstraints* k = aOut.mutable_constraints();
    k->set_min_clearance( mmOf( st.minClearance ) );
    k->set_min_track_width( mmOf( st.minTrackWidth ) );
    k->set_min_via_diameter( mmOf( st.minViaDiameter ) );
    k->set_min_through_drill( mmOf( st.minThroughDrill ) );
    k->set_min_annular_width( mmOf( st.minAnnularWidth ) );
    k->set_hole_clearance( mmOf( st.holeClearance ) );
    k->set_hole_to_hole( mmOf( st.holeToHole ) );
    k->set_copper_edge_clearance( mmOf( st.copperEdgeClearance ) );
    k->set_min_silk_text_height( mmOf( st.minSilkTextHeight ) );
    k->set_min_silk_text_thickness( mmOf( st.minSilkTextThickness ) );
}


HANDLER_RESULT<RulesResponse> KICADD_HANDLER_PCB::handleGetRules( const HANDLER_CONTEXT<GetRules>& aCtx )
{
    if( !board() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    RulesResponse out;
    packRules( out );
    return out;
}


HANDLER_RESULT<RulesResponse> KICADD_HANDLER_PCB::handleSetRules( const HANDLER_CONTEXT<SetRules>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    using kicadd::rules::STATE;
    const SetRules& req = aCtx.Request;
    const STATE     before = kicadd::rules::Capture( *b );
    STATE           st = before;
    const wxString  dflt = NETCLASS::Default;

    auto bad = [&]( const std::string& aMsg ) { return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, aMsg ) ); };

    // a fab's process first; what else is asked goes on top of it
    std::string presetNote;

    if( !req.preset().empty() )
    {
        std::optional<STATE> p = kicadd::setup::Preset( req.preset(), st, presetNote );

        if( !p )
            return bad( "no preset " + req.preset() + "; " + presetNote );

        st = *p;
    }
    auto nm = []( double aMm ) { return (int) std::llround( aMm * 1e6 ); };
    std::string currentNotes;

    for( const NetclassRule& c : req.classes() )
    {
        if( c.name().empty() || c.name().find( ',' ) != std::string::npos )
            return bad( "a net class needs a name without commas" );

        const wxString          name = wxString::FromUTF8( c.name() );
        kicadd::rules::CLASS&   k = st.classes[name];

        // a current instead of a width: IPC-2221 on the board's outer copper
        if( c.has_current() && !c.has_track_width() )
        {
            if( c.current() <= 0 || c.current() > 35 )
                return bad( c.name() + ": current is in A, 0 .. 35 (IPC-2221's range)" );

            const double rise = c.has_temp_rise() && c.temp_rise() > 0 ? c.temp_rise() : 10.0;
            double       outerUm, innerUm;
            kicadd::BoardCopperUm( *b, outerUm, innerUm );

            const double ipc = std::ceil( kicadd::ipc2221::TrackWidthMm( c.current(), rise, outerUm, true ) * 100 ) / 100;

            // a small current needs less than the board allows or Default uses: never narrower
            // than those (a power class at 0.12 mm under a 0.2 mm Default reads as a mistake)
            int floorNm = st.minTrackWidth;
            const char* floorWhy = "the board minimum";

            if( auto d = st.classes.find( wxS( "Default" ) ); d != st.classes.end() && d->second.trackWidth
                                                               && *d->second.trackWidth > floorNm && name != wxS( "Default" ) )
            {
                floorNm = *d->second.trackWidth;
                floorWhy = "the Default class's width";
            }

            const double w = std::max( ipc, floorNm / 1e6 );
            k.trackWidth = nm( w );

            char buf[400];
            std::snprintf( buf, sizeof( buf ), "%s: %.3g A -> %.2f mm tracks (IPC-2221, %.0f C rise, %.0f um outer copper)",
                           c.name().c_str(), c.current(), ipc, rise, outerUm );
            currentNotes += ( currentNotes.empty() ? "" : "; " ) + std::string( buf );

            if( w > ipc )
            {
                std::snprintf( buf, sizeof( buf ), ", raised to %.3g mm (%s)", w, floorWhy );
                currentNotes += buf;
            }

            if( innerUm > 0 )
            {
                std::snprintf( buf, sizeof( buf ), "; on the inner layers (%.1f um) it would take %.2f mm: keep it outside or widen it there",
                               innerUm, kicadd::ipc2221::TrackWidthMm( c.current(), rise, innerUm, false ) );
                currentNotes += buf;
            }
        }
        else if( c.has_current() )
        {
            return bad( c.name() + ": give track_width or current, not both" );
        }

        if( c.has_impedance() && ( c.has_track_width() || c.has_current() ) )
            return bad( c.name() + ": give track_width, current or impedance, not two of them" );

        if( c.has_diff_impedance() && c.has_diff_pair_width() && c.has_diff_pair_gap() )
            return bad( c.name() + ": diff_impedance works out the width (at diff_pair_gap) or the gap (at "
                        "diff_pair_width): give one of them, not both" );

        if( ( c.has_impedance() && !( c.impedance() > 0 ) ) || ( c.has_diff_impedance() && !( c.diff_impedance() > 0 ) ) )
            return bad( c.name() + ": an impedance is in ohm, above 0" );

        auto set = [&]( bool aHas, double aMm, std::optional<int>& aField, const char* aWhat ) -> std::string
        {
            if( !aHas )
                return "";

            if( aMm < 0 && name == dflt )
                return std::string( "the Default class needs a " ) + aWhat;

            aField = aMm < 0 ? std::nullopt : std::optional<int>( nm( aMm ) );
            return "";
        };

        for( const std::string& e : { set( c.has_clearance(), c.clearance(), k.clearance, "clearance" ),
                                      set( c.has_track_width(), c.track_width(), k.trackWidth, "track width" ),
                                      set( c.has_via_diameter(), c.via_diameter(), k.viaDiameter, "via diameter" ),
                                      set( c.has_via_drill(), c.via_drill(), k.viaDrill, "via drill" ),
                                      set( c.has_diff_pair_width(), c.diff_pair_width(), k.diffPairWidth, "diff pair width" ),
                                      set( c.has_diff_pair_gap(), c.diff_pair_gap(), k.diffPairGap, "diff pair gap" ) } )
        {
            if( !e.empty() )
                return bad( e );
        }

        if( k.viaDiameter && k.viaDrill && *k.viaDrill >= *k.viaDiameter )
            return bad( c.name() + ": the via drill must be smaller than its diameter" );
    }

    for( const std::string& r : req.remove_classes() )
    {
        const wxString name = wxString::FromUTF8( r );

        if( name == dflt )
            return bad( "the Default class cannot be removed" );

        if( !st.classes.erase( name ) )
            return bad( "no net class " + r );

        std::erase_if( st.patterns, [&]( const auto& p ) { return p.second == name; } );
    }

    for( const NetclassAssign& a : req.assign() )
    {
        const wxString pattern = wxString::FromUTF8( a.pattern() ), nc = wxString::FromUTF8( a.netclass() );

        if( pattern.IsEmpty() )
            return bad( "an assignment needs a net name pattern" );

        // a regular expression written as one (/.../ or ^...$) that does not compile matches nothing,
        // without a word from KiCad's matcher: refuse it here, before anything is written. (A sheet
        // path with wildcards, "/USB/D*", is tried as a wildcard too: only the closing / says regex.)
        const bool slashed = pattern.length() > 2 && pattern.StartsWith( wxS( "/" ) ) && pattern.EndsWith( wxS( "/" ) );

        if( !a.netclass().empty() && ( slashed || ( pattern.StartsWith( wxS( "^" ) ) && pattern.EndsWith( wxS( "$" ) ) ) ) )
        {
            const wxString re = slashed ? pattern.Mid( 1, pattern.length() - 2 ) : pattern;

            wxLogNull quiet;   // wxRegEx::Compile logs its error
            wxRegEx   test;

            if( !test.Compile( re, wxRE_ADVANCED ) )
                return bad( a.pattern() + ": not a valid regular expression (/.../ and ^...$ are one; "
                            "* and ? wildcards need neither)" );
        }

        auto it = std::find_if( st.patterns.begin(), st.patterns.end(),
                                [&]( const auto& p ) { return p.first == pattern; } );

        if( nc.IsEmpty() )
        {
            if( it == st.patterns.end() )
                return bad( "no assignment for the pattern " + a.pattern() );

            st.patterns.erase( it );
            continue;
        }

        if( !st.classes.count( nc ) )
            return bad( "no net class " + a.netclass() + " (add it in classes)" );

        if( it != st.patterns.end() )
            it->second = nc;
        else
            st.patterns.emplace_back( pattern, nc );
    }

    const BoardConstraints& k = req.constraints();

    if( k.has_min_clearance() )         st.minClearance = nm( k.min_clearance() );
    if( k.has_min_track_width() )       st.minTrackWidth = nm( k.min_track_width() );
    if( k.has_min_via_diameter() )      st.minViaDiameter = nm( k.min_via_diameter() );
    if( k.has_min_through_drill() )     st.minThroughDrill = nm( k.min_through_drill() );
    if( k.has_min_annular_width() )     st.minAnnularWidth = nm( k.min_annular_width() );
    if( k.has_hole_clearance() )        st.holeClearance = nm( k.hole_clearance() );
    if( k.has_hole_to_hole() )          st.holeToHole = nm( k.hole_to_hole() );
    if( k.has_copper_edge_clearance() ) st.copperEdgeClearance = nm( k.copper_edge_clearance() );
    if( k.has_min_silk_text_height() )  st.minSilkTextHeight = nm( k.min_silk_text_height() );
    if( k.has_min_silk_text_thickness() ) st.minSilkTextThickness = nm( k.min_silk_text_thickness() );

    // controlled impedance: widths (and pair gaps) from the stackup, once the clearances are set
    std::string zNotes;

    for( const NetclassRule& c : req.classes() )
    {
        if( !c.has_impedance() && !c.has_diff_impedance() )
            continue;

        const wxString        name = wxString::FromUTF8( c.name() );
        kicadd::rules::CLASS& k = st.classes[name];
        PCB_LAYER_ID          layer = F_Cu;

        if( !c.impedance_layer().empty() )
        {
            int id = b->GetLayerID( wxString::FromUTF8( c.impedance_layer() ) );

            if( id < 0 || !IsCopperLayer( id ) || !b->GetEnabledLayers().Contains( (PCB_LAYER_ID) id ) )
                return bad( c.name() + ": impedance_layer " + c.impedance_layer() + " is not a copper layer of this board" );

            layer = (PCB_LAYER_ID) id;
        }

        std::string                                     err;
        std::optional<kicadd::impedance::LAYER_LINE>    line = kicadd::impedance::Line( *b, layer, err );

        if( !line )
            return bad( c.name() + ": " + LSET::Name( layer ).ToStdString() + ": " + err );

        auto mmStr = []( double aMm )
        {
            char buf[32];
            std::snprintf( buf, sizeof( buf ), "%.3f", aMm );
            return std::string( buf );
        };
        std::string note = c.name() + " on " + LSET::Name( layer ).ToStdString() + " ("
                           + kicadd::impedance::Describe( *line ) + "):";
        double      singleW = 0;

        if( c.has_impedance() )
        {
            kicadd::zcalc::RESULT r = kicadd::zcalc::Width( line->line, c.impedance() );

            if( !r.ok )
                return bad( c.name() + ": " + std::to_string( (int) std::lround( c.impedance() ) ) + " ohm: " + r.error );

            const double w = kicadd::impedance::Mm( r.width );
            singleW = w;
            k.trackWidth = nm( w );

            char buf[96];
            std::snprintf( buf, sizeof( buf ), " %s mm tracks for %.0f ohm", mmStr( w ).c_str(), c.impedance() );
            note += buf;

            if( nm( w ) < st.minTrackWidth )
                note += " (below the board's minimum track width " + mmStr( st.minTrackWidth / 1e6 ) + " mm: a thinner "
                        "dielectric to the plane, or a fab that goes thinner)";
        }

        if( c.has_diff_impedance() )
        {
            const int clearance = std::max( k.clearance.value_or( st.classes[dflt].clearance.value_or( 0 ) ), st.minClearance );
            kicadd::zcalc::RESULT r;
            std::string           how;

            if( c.has_diff_pair_width() && c.diff_pair_width() > 0 )
            {
                r = kicadd::zcalc::PairGap( line->line, c.diff_impedance(), c.diff_pair_width() * 1e-3 );
                how = "the gap at the width given";
            }
            else
            {
                const double gapMm = c.has_diff_pair_gap() && c.diff_pair_gap() > 0 ? c.diff_pair_gap()
                                                                                     : clearance / 1e6;

                if( !( gapMm > 0 ) )
                    return bad( c.name() + ": diff_impedance needs a diff_pair_gap (the class has no clearance)" );

                r = kicadd::zcalc::PairWidth( line->line, c.diff_impedance(), gapMm * 1e-3 );
                how = c.has_diff_pair_gap() ? "the width at the gap given" : "the width at the class's clearance as the gap";
            }

            if( !r.ok )
                return bad( c.name() + ": " + std::to_string( (int) std::lround( c.diff_impedance() ) ) + " ohm pair: " + r.error );

            const double w = kicadd::impedance::Mm( r.width ), g = kicadd::impedance::Mm( r.gap );
            k.diffPairWidth = nm( w );
            k.diffPairGap = nm( g );

            char buf[200];
            std::snprintf( buf, sizeof( buf ), " pairs %s mm wide, %s mm apart for %.0f ohm differential (%s)",
                           mmStr( w ).c_str(), mmStr( g ).c_str(), c.diff_impedance(), how.c_str() );
            note += buf;

            if( nm( g ) < clearance )
                note += "; the gap is below the class's clearance " + mmStr( clearance / 1e6 ) + " mm: DRC will flag the pair";

            if( nm( w ) < st.minTrackWidth )
                note += "; the width is below the board's minimum track width " + mmStr( st.minTrackWidth / 1e6 ) + " mm";
        }

        std::vector<PCB_LAYER_ID> open = kicadd::impedance::WithoutZone( *b, line->planes );

        for( PCB_LAYER_ID p : open )
            note += "; " + LSET::Name( p ).ToStdString() + " has no copper zone yet: pour the plane (zones create) or "
                    "the impedance does not hold";

        // the same target on the other copper layers (the class has one width for all)
        if( c.has_impedance() )
        {
            std::string others;

            for( PCB_LAYER_ID l : LSET::AllCuMask( b->GetCopperLayerCount() ).CuStack() )
            {
                if( l == layer )
                    continue;

                std::string                                  e;
                std::optional<kicadd::impedance::LAYER_LINE> o = kicadd::impedance::Line( *b, l, e );
                kicadd::zcalc::RESULT                        r;

                if( !o || !( r = kicadd::zcalc::Width( o->line, c.impedance() ) ).ok )
                    continue;

                if( const double w = kicadd::impedance::Mm( r.width ); std::fabs( w - singleW ) >= 0.0005 )
                    others += ( others.empty() ? "" : ", " ) + LSET::Name( l ).ToStdString() + " " + mmStr( w );
            }

            if( !others.empty() )
                note += "; the class has one width: on other layers it takes " + others + " mm (keep these nets on "
                        + LSET::Name( layer ).ToStdString() + ", or set impedance_layer)";
        }

        zNotes += ( zNotes.empty() ? "" : "\n" ) + note;
    }

    if( !zNotes.empty() )
        zNotes += "\n" + kicadd::impedance::Source( *b );

    RulesResponse out;
    std::string   note = presetNote;

    for( const std::string& n : { currentNotes, zNotes } )
        if( !n.empty() )
            note += ( note.empty() ? "" : "\n" ) + n;

    out.set_note( note );

    if( !( st == before ) )
    {
        kicadd::rules::Apply( *b, st );
        rulesChanged();

        std::vector<std::string> what;

        if( req.classes_size() )
            what.push_back( std::to_string( req.classes_size() ) + " net class(es)" );

        if( req.remove_classes_size() )
            what.push_back( std::to_string( req.remove_classes_size() ) + " removed" );

        if( req.assign_size() )
            what.push_back( std::to_string( req.assign_size() ) + " assignment(s)" );

        if( req.has_constraints() )
            what.push_back( "constraints" );

        if( !req.preset().empty() )
            what.insert( what.begin(), "preset " + req.preset() );

        std::string label = "set rules:";

        for( size_t i = 0; i < what.size(); ++i )
            label += ( i ? ", " : " " ) + what[i];

        HISTORY_ENTRY entry;
        entry.label = label;
        entry.rulesBefore = std::make_shared<STATE>( before );
        entry.rulesAfter = std::make_shared<STATE>( st );
        record( std::move( entry ) );
        out.set_history_label( label );
    }

    // what each pattern given catches: a pattern that misses nets only for their sheet path
    // ("USB*_P" on "/USBUP_P") would otherwise go unnoticed until a check reads the wrong class
    for( const NetclassAssign& a : req.assign() )
    {
        if( a.netclass().empty() )
            continue;

        EDA_COMBINED_MATCHER     matcher( wxString::FromUTF8( a.pattern() ), CTX_NETCLASS );
        EDA_COMBINED_MATCHER     leaf( wxString::FromUTF8( a.pattern() ), CTX_NETCLASS );
        int                      hits = 0;
        int                      named = 0;
        std::vector<std::string> missed;

        for( const NETINFO_ITEM* net : b->GetNetInfo() )
        {
            if( !net || net->GetNetCode() <= 0 )
                continue;

            const wxString name = net->GetNetname();

            if( name.StartsWith( wxS( "unconnected-(" ) ) )
                continue;

            named++;

            if( matcher.StartsWith( name ) )
            {
                hits++;
                continue;
            }

            const int slash = name.Find( '/', true );

            if( slash != wxNOT_FOUND && leaf.StartsWith( name.Mid( slash + 1 ) ) )
                missed.push_back( name.ToStdString( wxConvUTF8 ) );
        }

        std::string line = a.pattern() + " -> " + a.netclass() + ": " + std::to_string( hits ) + " net(s)";

        if( !missed.empty() )
        {
            std::sort( missed.begin(), missed.end() );
            line += "; " + std::to_string( missed.size() ) + " more only under a sheet path, not matched: ";

            for( size_t i = 0; i < missed.size() && i < 4; ++i )
                line += ( i ? ", " : "" ) + missed[i];

            if( missed.size() > 4 )
                line += ", ...";

            const std::string p = a.pattern();
            line += " (\"*" + ( p.rfind( '/', 0 ) == 0 ? p.substr( 1 ) : p ) + "\" matches with any path)";
        }
        else if( hits == 0 && named == 0 )
        {
            // S3-7: set before the first sync_pcb, the rule looked lost
            line += " (the board has no nets yet: the assignment is kept in the project and applies to the nets "
                    "sync_pcb brings in; an empty netclass removes it)";
        }
        else if( hits == 0 )
        {
            line += " (no net on the board matches now; the assignment is kept and applies to matching nets "
                    "added later, e.g. by sync_pcb; patterns are whole names, * and ? wildcards, /regex/; an empty "
                    "netclass removes it)";
        }

        out.add_assign_matches( line );
    }

    packRules( out );
    return out;
}


KICADD_HANDLER_PCB::ZONE_STATE KICADD_HANDLER_PCB::zoneStateOf( const ZONE* aZone )
{
    ZONE_STATE st;
    st.id = aZone->m_Uuid;
    st.clearance = aZone->GetLocalClearance().value_or( 0 );
    st.minWidth = aZone->GetMinThickness();
    st.gap = aZone->GetThermalReliefGap();
    st.spoke = aZone->GetThermalReliefSpokeWidth();
    st.priority = aZone->GetAssignedPriority();
    st.connection = (int) aZone->GetPadConnection();
    return st;
}


void KICADD_HANDLER_PCB::setZoneState( ZONE* aZone, const ZONE_STATE& aState )
{
    aZone->SetLocalClearance( aState.clearance );
    aZone->SetMinThickness( aState.minWidth );
    aZone->SetThermalReliefGap( aState.gap );
    aZone->SetThermalReliefSpokeWidth( aState.spoke );
    aZone->SetAssignedPriority( aState.priority );
    aZone->SetPadConnection( (ZONE_CONNECTION) aState.connection );
}


HANDLER_RESULT<ZonesResponse> KICADD_HANDLER_PCB::handleZones( const HANDLER_CONTEXT<Zones>& aCtx )
{
    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    const Zones& req = aCtx.Request;
    const bool   change = req.has_clearance() || req.has_min_width() || req.has_priority() || !req.connection().empty()
                        || req.has_thermal_gap() || req.has_thermal_spoke();
    const bool   chosen = req.all() || !req.nets().empty() || !req.layers().empty() || !req.ids().empty();

    auto bad = [&]( const std::string& aMsg ) { return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, aMsg ) ); };

    if( req.has_keepout() && ( change || chosen || req.has_create() || req.remove() || req.outline_size() || req.outline_board() ) )
        return bad( "keepout makes a new keepout: nothing else in the same call" );

    if( change && !chosen )
        return bad( "which zones: nets, layers, ids or all=true" );

    std::optional<ZONE_CONNECTION> conn;

    if( req.connection() == "solid" )             conn = ZONE_CONNECTION::FULL;
    else if( req.connection() == "thermal" )      conn = ZONE_CONNECTION::THERMAL;
    else if( req.connection() == "none" )         conn = ZONE_CONNECTION::NONE;
    else if( req.connection() == "thermal_tht" )  conn = ZONE_CONNECTION::THT_THERMAL;
    else if( !req.connection().empty() )
        return bad( "connection is solid, thermal, none or thermal_tht" );

    std::vector<ZONE*> zones;
    std::vector<ZONE*> keepouts;   // only by their ids: nets, layers and all mean pours

    for( ZONE* zone : b->Zones() )
    {
        if( zone->IsTeardropArea() )
            continue;

        if( zone->GetIsRuleArea() )
        {
            if( !chosen || std::any_of( req.ids().begin(), req.ids().end(), [&]( const std::string& id )
                                        { return !id.empty() && zone->m_Uuid.AsStdString().rfind( id, 0 ) == 0; } ) )
                keepouts.push_back( zone );

            continue;
        }

        bool take = req.all() || !chosen;

        for( const std::string& n : req.nets() )
            take |= zone->GetNetname() == wxString::FromUTF8( n ) || zone->GetNetname() == wxS( "/" ) + wxString::FromUTF8( n );

        for( const std::string& l : req.layers() )
            take |= zone->GetLayerSet().Contains( b->GetLayerID( wxString::FromUTF8( l ) ) );

        for( const std::string& id : req.ids() )
            take |= zone->m_Uuid.AsStdString().rfind( id, 0 ) == 0;

        if( take )
            zones.push_back( zone );
    }

    if( chosen && !keepouts.empty() && ( change || req.outline_board() ) )
        return bad( keepouts.front()->m_Uuid.AsStdString().substr( 0, 8 ) + " is a keepout: it can get a new outline or be removed, no settings" );

    if( change && zones.empty() )
        return bad( "no copper zone matches" );

    // remove and outline take a keepout like any other zone
    const bool keepoutEdit = chosen && !keepouts.empty() && ( req.remove() || req.outline_size() > 0 );

    if( keepoutEdit )
        zones.insert( zones.end(), keepouts.begin(), keepouts.end() );

    ZonesResponse out;

    // the zones as they are now, in the answer
    auto listZones = [&]()
    {
        auto mmOf = []( int aNm ) { return aNm / 1e6; };

        for( ZONE* zone : keepouts )
        {
            ZoneInfo* z = out.add_keepouts();
            z->set_id( zone->m_Uuid.AsStdString() );
            z->set_name( zone->GetZoneName().ToStdString( wxConvUTF8 ) );

            for( PCB_LAYER_ID layer : LSET( zone->GetLayerSet() & LSET::AllCuMask() ).Seq() )
                z->add_layers( LSET::Name( layer ).ToStdString() );

            for( auto [no, what] : { std::pair{ zone->GetDoNotAllowTracks(), "tracks" }, std::pair{ zone->GetDoNotAllowVias(), "vias" },
                                     std::pair{ zone->GetDoNotAllowZoneFills(), "pour" }, std::pair{ zone->GetDoNotAllowPads(), "pads" },
                                     std::pair{ zone->GetDoNotAllowFootprints(), "footprints" } } )
            {
                if( no )
                    z->add_forbids( what );
            }
        }

        for( ZONE* zone : zones )
        {
            if( zone->GetIsRuleArea() )
                continue;

            ZoneInfo* z = out.add_zones();
            z->set_id( zone->m_Uuid.AsStdString() );   // older files have ids that differ only at the end
            z->set_name( zone->GetZoneName().ToStdString() );
            z->set_net( zone->GetNetname().ToStdString() );

            for( PCB_LAYER_ID layer : zone->GetLayerSet().Seq() )
                z->add_layers( LSET::Name( layer ).ToStdString() );

            z->set_priority( (int) zone->GetAssignedPriority() );
            z->set_clearance( mmOf( zone->GetLocalClearance().value_or( 0 ) ) );
            z->set_min_width( mmOf( zone->GetMinThickness() ) );

            switch( zone->GetPadConnection() )
            {
            case ZONE_CONNECTION::FULL:        z->set_connection( "solid" ); break;
            case ZONE_CONNECTION::THERMAL:     z->set_connection( "thermal" ); break;
            case ZONE_CONNECTION::NONE:        z->set_connection( "none" ); break;
            case ZONE_CONNECTION::THT_THERMAL: z->set_connection( "thermal_tht" ); break;
            default:                           z->set_connection( "inherited" ); break;
            }

            z->set_thermal_gap( mmOf( zone->GetThermalReliefGap() ) );
            z->set_thermal_spoke( mmOf( zone->GetThermalReliefSpokeWidth() ) );
            z->set_filled( zone->IsFilled() );
        }
    };

    // the settings asked for, on one zone (inside a commit)
    auto applySettings = [&]( ZONE* zone )
    {
        auto nm = []( double aMm ) { return (int) std::llround( aMm * 1e6 ); };

        if( req.has_clearance() )     zone->SetLocalClearance( nm( req.clearance() ) );
        if( req.has_min_width() )     zone->SetMinThickness( nm( req.min_width() ) );
        if( req.has_priority() )      zone->SetAssignedPriority( (unsigned) std::max( 0, req.priority() ) );
        if( conn )                    zone->SetPadConnection( *conn );
        if( req.has_thermal_gap() )   zone->SetThermalReliefGap( nm( req.thermal_gap() ) );
        if( req.has_thermal_spoke() ) zone->SetThermalReliefSpokeWidth( nm( req.thermal_spoke() ) );
    };

    // remove / outline: chosen by ids, nets or layers (all=true too for remove); an outline takes
    // settings along, one edit
    if( req.remove() || req.outline_size() > 0 || req.outline_board() )
    {
        if( req.remove() && ( req.outline_size() > 0 || req.outline_board() ) )
            return bad( "remove or outline, not both" );

        if( req.has_create() )
            return bad( "create makes a new zone: not together with " + std::string( req.remove() ? "remove" : "outline" )
                        + " (a new zone's outline goes inside create)" );

        if( change && req.remove() )
            return bad( "remove deletes the zones chosen: no settings with it" );

        if( !chosen )
            return bad( "which zones: ids (from the list), nets, layers" + std::string( req.remove() ? " or all=true" : "" ) );

        if( zones.empty() )
            return bad( "no copper zone matches" );

        if( req.outline_size() > 0 && zones.size() != 1 )
            return bad( "outline: " + std::to_string( zones.size() ) + " zones match; choose one (ids)" );

        if( req.outline_size() > 0 && req.outline_size() < 3 )
            return bad( "an outline needs at least 3 points" );

        if( std::optional<ApiResponseStatus> wait = busy() )
            return tl::unexpected( *wait );

        HISTORY_ENTRY entry;
        MoveResponse  ignored;
        auto          what = [&]( const ZONE* z )
        {
            return ( z->GetIsRuleArea() ? std::string( "keepout" ) : z->GetNetname().ToStdString() ) + " on "
                   + ( z->GetLayerSet().count() == 1 ? LSET::Name( z->GetLayerSet().Seq().front() ).ToStdString()
                                                     : std::to_string( z->GetLayerSet().count() ) + " layers" );
        };

        if( req.remove() )
        {
            for( ZONE* zone : zones )
                entry.itemsRemoved.push_back( snapshotItem( zone ) );

            entry.label = zones.size() == 1 ? "removed zone " + what( zones.front() )
                                            : "removed " + std::to_string( zones.size() ) + " zones";
            runCommit(
                    [&]( BOARD_COMMIT& aCommit )
                    {
                        for( ZONE* zone : zones )
                            aCommit.Remove( zone );

                        return std::vector<KIID>();
                    },
                    wxString::FromUTF8( "Agent: " + entry.label ), ignored );

            if( keepoutEdit )
                keepoutsChanged();

            out.set_history_label( entry.label );
            out.set_changed( (int) zones.size() );
            record( std::move( entry ) );
            return out;    // nothing left to list
        }

        if( req.outline_board() )
        {
            SHAPE_POLY_SET   board;
            SHAPE_LINE_CHAIN chain;

            if( !b->GetBoardPolygonOutlines( board, false ) || !biggestOutline( board, chain ) )
                return bad( "the board has no closed outline on Edge.Cuts" + edgeCutsInFootprints( *b ) );

            int same = 0;

            for( ZONE* zone : zones )
            {
                const SHAPE_POLY_SET* poly = zone->Outline();

                if( poly->OutlineCount() == 1 && poly->HoleCount( 0 ) == 0 && sameOutline( poly->COutline( 0 ), chain ) )
                    same++, out.add_notes( "zone " + what( zone ) + " is the board outline already" );
            }

            if( same == (int) zones.size() && !change )
                return out;

            if( change )
                same = 0;   // the settings change every one

            entry.label = zones.size() == 1 ? "zone " + what( zones.front() ) + " to the board outline"
                                            : std::to_string( zones.size() - same ) + " zones to the board outline";
            runCommit(
                    [&]( BOARD_COMMIT& aCommit )
                    {
                        for( ZONE* zone : zones )
                        {
                            const SHAPE_POLY_SET* poly = zone->Outline();

                            if( !change && poly->OutlineCount() == 1 && poly->HoleCount( 0 ) == 0 && sameOutline( poly->COutline( 0 ), chain ) )
                                continue;

                            HISTORY_ENTRY::ITEM_SNAPSHOT was = snapshotItem( zone );
                            aCommit.Modify( zone );
                            applySettings( zone );
                            zone->Outline()->RemoveAllContours();
                            zone->Outline()->AddOutline( chain );
                            zone->UnFill();
                            zone->SetNeedRefill( true );
                            entry.itemsChanged.emplace_back( std::move( was ), snapshotItem( zone ) );
                        }

                        return std::vector<KIID>();
                    },
                    wxString::FromUTF8( "Agent: " + entry.label ), ignored );

            out.set_history_label( entry.label );
            out.set_changed( (int) zones.size() - same );
            record( std::move( entry ) );
            listZones();   // (beta.24: the answer listed none)
            return out;
        }

        ZONE*                     zone = zones.front();
        HISTORY_ENTRY::ITEM_SNAPSHOT before = snapshotItem( zone );
        SHAPE_LINE_CHAIN          chain;

        for( const Point& p : req.outline() )
            chain.Append( VECTOR2I( p.x(), p.y() ) );

        chain.SetClosed( true );
        entry.label = "new outline" + std::string( change ? " and settings" : "" ) + " for zone " + what( zone );
        runCommit(
                [&]( BOARD_COMMIT& aCommit )
                {
                    aCommit.Modify( zone );
                    applySettings( zone );
                    zone->Outline()->RemoveAllContours();
                    zone->Outline()->AddOutline( chain );
                    zone->UnFill();
                    zone->SetNeedRefill( true );
                    return std::vector<KIID>();
                },
                wxString::FromUTF8( "Agent: " + entry.label ), ignored );

        if( keepoutEdit )
            keepoutsChanged();

        entry.itemsChanged.emplace_back( std::move( before ), snapshotItem( zone ) );
        out.set_history_label( entry.label );
        out.set_changed( 1 );
        record( std::move( entry ) );
    }

    if( req.has_keepout() )
    {
        if( std::optional<ApiResponseStatus> wait = busy() )
            return tl::unexpected( *wait );

        std::string              err, label;
        std::vector<std::string> notes;
        ZONE*                    zone = createKeepout( req.keepout(), err, label, notes );

        if( !zone )
            return bad( err );

        for( const std::string& n : notes )
            out.add_notes( n );

        zones.clear();
        keepouts = { zone };
        out.set_history_label( label );
        out.set_changed( 1 );
    }
    else if( req.has_create() )
    {
        if( change || chosen )
            return bad( "create makes a new zone: give its settings inside create, not the zones to change" );

        if( std::optional<ApiResponseStatus> wait = busy() )
            return tl::unexpected( *wait );

        std::string err, label;
        std::vector<std::string> notes;
        ZONE*                    zone = createZone( req.create(), err, label, notes );

        if( !zone )
            return bad( err );

        for( const std::string& n : notes )
            out.add_notes( n );

        zones = { zone };
        keepouts.clear();
        out.set_history_label( label );
        out.set_changed( 1 );
    }
    else if( change && req.outline_size() == 0 )
    {
        if( std::optional<ApiResponseStatus> wait = busy() )
            return tl::unexpected( *wait );

        HISTORY_ENTRY entry;
        MoveResponse  ignored;

        for( ZONE* zone : zones )
            entry.zonesBefore.push_back( zoneStateOf( zone ) );

        runCommit(
                [&]( BOARD_COMMIT& aCommit )
                {
                    for( ZONE* zone : zones )
                    {
                        aCommit.Modify( zone );
                        applySettings( zone );
                    }

                    return std::vector<KIID>();
                },
                wxString::Format( wxS( "Agent: zone settings (%d)" ), (int) zones.size() ), ignored );

        for( ZONE* zone : zones )
            entry.zonesAfter.push_back( zoneStateOf( zone ) );

        if( entry.zonesAfter != entry.zonesBefore )
        {
            entry.label = "zone settings of " + std::to_string( zones.size() ) + " zone(s)";
            out.set_history_label( entry.label );
            out.set_changed( (int) zones.size() );
            record( std::move( entry ) );
        }
    }

    listZones();
    return out;
}


KICADD_HANDLER_PCB::HISTORY_ENTRY::ITEM_SNAPSHOT KICADD_HANDLER_PCB::snapshotItem( const BOARD_ITEM* aItem )
{
    BOARD_ITEM* copy = static_cast<BOARD_ITEM*>( aItem->Clone() );
    wxString    net;

    if( copy->IsConnected() )
    {
        BOARD_CONNECTED_ITEM* ci = static_cast<BOARD_CONNECTED_ITEM*>( copy );
        net = ci->GetNetCode() > 0 ? ci->GetNetname() : wxString();
        ci->SetNet( NETINFO_LIST::OrphanedItem() );
    }

    copy->SetParent( nullptr );
    return { std::shared_ptr<BOARD_ITEM>( copy ), net };
}


namespace
{

std::string mm4( double aMm )
{
    char buf[32];
    std::snprintf( buf, sizeof( buf ), "%.4g", aMm );
    return buf;
}



} // namespace


ZONE* KICADD_HANDLER_PCB::createZone( const ZoneCreate& aReq, std::string& aError, std::string& aLabel,
                                      std::vector<std::string>& aNotes )
{
    BOARD* b = board();
    auto   nm = []( double aMm ) { return (int) std::llround( aMm * 1e6 ); };

    NETINFO_ITEM* net = b->FindNet( NETINFO_LIST::UNCONNECTED );

    if( !aReq.net().empty() )
    {
        net = kicadd::FindNetLoose( *b, aReq.net(), &aError );

        if( !net )
        {
            return nullptr;
        }
    }

    // layers: default the outer ones
    LSET layers;
    const LSET copper = b->GetEnabledLayers() & LSET::AllCuMask();

    if( aReq.layers().empty() )
    {
        layers = LSET( { F_Cu, B_Cu } ) & copper;
    }
    else
    {
        for( const std::string& l : aReq.layers() )
        {
            if( l == "all" )
            {
                layers |= copper;
                continue;
            }

            int id = b->GetLayerID( wxString::FromUTF8( l ) );

            if( id < 0 || !copper.Contains( ToLAYER_ID( id ) ) )
            {
                aError = "no copper layer " + l + " on this board";
                return nullptr;
            }

            layers.set( ToLAYER_ID( id ) );
        }
    }

    std::optional<ZONE_CONNECTION> conn;

    if( aReq.connection() == "solid" )             conn = ZONE_CONNECTION::FULL;
    else if( aReq.connection() == "thermal" )      conn = ZONE_CONNECTION::THERMAL;
    else if( aReq.connection() == "none" )         conn = ZONE_CONNECTION::NONE;
    else if( aReq.connection() == "thermal_tht" )  conn = ZONE_CONNECTION::THT_THERMAL;
    else if( !aReq.connection().empty() )
    {
        aError = "connection is solid, thermal, none or thermal_tht";
        return nullptr;
    }

    // the outline: the points given, else the board's (its biggest piece)
    SHAPE_LINE_CHAIN chain;

    if( aReq.outline_size() > 0 )
    {
        if( aReq.outline_size() < 3 )
        {
            aError = "an outline needs at least 3 points";
            return nullptr;
        }

        for( const Point& p : aReq.outline() )
            chain.Append( VECTOR2I( p.x(), p.y() ) );
    }
    else
    {
        SHAPE_POLY_SET outline;

        if( !b->GetBoardPolygonOutlines( outline, false ) || outline.OutlineCount() == 0 )
        {
            aError = "the board has no closed outline on Edge.Cuts (board_outline draws one), or give outline points"
                     + edgeCutsInFootprints( *b );
            return nullptr;
        }

        int best = 0;

        for( int i = 1; i < outline.OutlineCount(); ++i )
        {
            if( std::abs( outline.Outline( i ).Area() ) > std::abs( outline.Outline( best ).Area() ) )
                best = i;
        }

        chain = outline.Outline( best );
    }

    chain.SetClosed( true );

    // The zones of other nets it shares copper with. Where two overlap, the one of the higher
    // priority is filled and the other keeps clear of it; at the same priority KiCad breaks the
    // tie by the zones' ids, which is no one's intent.
    struct OVERLAP { const ZONE* zone; double area; std::string layers; };
    std::vector<OVERLAP> overlaps;
    SHAPE_POLY_SET       mine;
    mine.AddOutline( chain );
    mine.Simplify();

    for( const ZONE* other : b->Zones() )
    {
        LSET shared = other->GetLayerSet() & layers;

        if( other->GetIsRuleArea() || other->IsTeardropArea() || other->GetNetCode() == net->GetNetCode()
            || shared.none() || !other->GetBoundingBox().Intersects( mine.BBox() ) )
        {
            continue;
        }

        SHAPE_POLY_SET theirs = *other->Outline();
        theirs.ClearArcs();
        SHAPE_POLY_SET both = theirs;
        both.BooleanIntersection( mine );

        if( both.Area() < 1e10 )   // 0.01 mm^2
            continue;

        std::string names;

        for( PCB_LAYER_ID l : shared.Seq() )
            names += ( names.empty() ? "" : "+" ) + LSET::Name( l ).ToStdString();

        overlaps.push_back( { other, theirs.Area(), names } );
    }

    auto zoneName = []( const OVERLAP& aOverlap )
    {
        return ( aOverlap.zone->GetNetCode() > 0 ? aOverlap.zone->GetNetname().ToStdString() : std::string( "(no net)" ) )
               + " on " + aOverlap.layers;
    };

    unsigned priority = (unsigned) std::max( 0, aReq.priority() );

    // No priority given: a zone inside bigger ones goes above them (an island of +3V3 in the GND pour)
    if( !aReq.has_priority() )
    {
        std::string under;

        for( const OVERLAP& o : overlaps )
        {
            if( o.area > mine.Area() * 1.05 )
            {
                priority = std::max( priority, o.zone->GetAssignedPriority() + 1 );
                under += ( under.empty() ? "" : ", " ) + zoneName( o );
            }
        }

        if( priority > 0 )
        {
            aNotes.push_back( "priority " + std::to_string( priority ) + ": above the bigger zone(s) it lies in (" + under
                              + "), which keep clear of it" );
        }
    }

    for( const OVERLAP& o : overlaps )
    {
        if( o.zone->GetAssignedPriority() == priority )
        {
            aNotes.push_back( "warning: it overlaps the zone " + zoneName( o ) + " at the same priority "
                              + std::to_string( priority ) + ": which of the two is filled where they overlap is "
                              "arbitrary. Give one the higher priority (it is filled, the other keeps clear of it): "
                              "zones ids=[\"" + o.zone->m_Uuid.AsStdString() + "\"] priority="
                              + std::to_string( priority + 1 ) + " for that one, or undo and create with priority / "
                              "an outline that does not overlap" );
        }
    }

    ZONE* zone = new ZONE( b );
    b->GetDesignSettings().GetDefaultZoneSettings().ExportSetting( *zone );
    zone->SetLayerSet( layers );
    zone->SetNet( net );
    zone->Outline()->RemoveAllContours();
    zone->Outline()->AddOutline( chain );
    zone->SetAssignedPriority( priority );
    zone->SetHatchStyle( ZONE_BORDER_DISPLAY_STYLE::DIAGONAL_EDGE );
    zone->SetIsFilled( false );

    if( aReq.has_clearance() )  zone->SetLocalClearance( nm( aReq.clearance() ) );
    if( aReq.has_min_width() )  zone->SetMinThickness( nm( aReq.min_width() ) );
    if( conn )                  zone->SetPadConnection( *conn );
    if( !aReq.name().empty() )  zone->SetZoneName( wxString::FromUTF8( aReq.name() ) );

    std::string layerNames;

    for( PCB_LAYER_ID l : layers.Seq() )
        layerNames += ( layerNames.empty() ? "" : "+" ) + LSET::Name( l ).ToStdString();

    aLabel = "new zone " + ( net->GetNetCode() > 0 ? net->GetNetname().ToStdString() : std::string( "(no net)" ) )
             + " on " + layerNames;

    MoveResponse ignored;
    runCommit(
            [&]( BOARD_COMMIT& aCommit )
            {
                aCommit.Add( zone );
                return std::vector<KIID>();
            },
            wxString::FromUTF8( "Agent: " + aLabel ), ignored );

    HISTORY_ENTRY entry;
    entry.label = aLabel;
    entry.itemsAdded.push_back( snapshotItem( zone ) );
    record( std::move( entry ) );
    return zone;
}


ZONE* KICADD_HANDLER_PCB::createKeepout( const ZoneKeepout& aReq, std::string& aError, std::string& aLabel,
                                         std::vector<std::string>& aNotes )
{
    BOARD*     b = board();
    const LSET copper = b->GetEnabledLayers() & LSET::AllCuMask();
    LSET       layers;

    for( const std::string& l : aReq.layers() )
    {
        const int id = l == "all" ? -1 : (int) b->GetLayerID( wxString::FromUTF8( l ) );

        if( l == "all" )
        {
            layers |= copper;
        }
        else if( id < 0 || !copper.Contains( ToLAYER_ID( id ) ) )
        {
            aError = "no copper layer " + l + " on this board";
            return nullptr;
        }
        else
        {
            layers.set( ToLAYER_ID( id ) );
        }
    }

    if( aReq.layers().empty() )
        layers = copper;

    bool tracks = aReq.forbid().empty(), vias = tracks, pour = tracks;

    for( const std::string& f : aReq.forbid() )
    {
        if( f == "tracks" )     tracks = true;
        else if( f == "vias" )  vias = true;
        else if( f == "pour" )  pour = true;
        else
        {
            aError = "keepout.forbid: tracks, vias, pour (default all three)";
            return nullptr;
        }
    }

    SHAPE_LINE_CHAIN chain;

    for( const Point& p : aReq.outline() )
        chain.Append( VECTOR2I( p.x(), p.y() ) );

    chain.SetClosed( true );

    if( chain.PointCount() >= 4 && chain.SelfIntersecting() )
    {
        aError = "keepout.outline crosses itself";
        return nullptr;
    }

    if( chain.PointCount() < 3 || std::abs( chain.Area() ) < 1e10 )   // 0.01 mm^2
    {
        aError = "keepout: rect [x0, y0, x1, y1] or outline [[x, y], ...] (3 points or more) in mm";
        return nullptr;
    }

    ZONE* zone = new ZONE( b );
    zone->SetIsRuleArea( true );
    zone->SetDoNotAllowTracks( tracks );
    zone->SetDoNotAllowVias( vias );
    zone->SetDoNotAllowZoneFills( pour );
    zone->SetDoNotAllowPads( false );
    zone->SetDoNotAllowFootprints( false );
    zone->SetLayerSet( layers );
    zone->Outline()->RemoveAllContours();
    zone->Outline()->AddOutline( chain );
    zone->SetHatchStyle( ZONE_BORDER_DISPLAY_STYLE::DIAGONAL_EDGE );

    if( !aReq.name().empty() )
        zone->SetZoneName( wxString::FromUTF8( aReq.name() ) );

    std::string layerNames;

    for( PCB_LAYER_ID l : layers.Seq() )
        layerNames += ( layerNames.empty() ? "" : "+" ) + LSET::Name( l ).ToStdString();

    aLabel = "new keepout" + ( aReq.name().empty() ? std::string() : " " + aReq.name() ) + " on " + layerNames;

    // what is in it already: kept, DRC lists it
    SHAPE_POLY_SET area( chain );
    int            nTracks = 0, nVias = 0;

    for( PCB_TRACK* t : b->Tracks() )
    {
        const bool via = t->Type() == PCB_VIA_T;

        if( !( via ? vias : tracks ) )
            continue;

        for( PCB_LAYER_ID l : LSET( t->GetLayerSet() & layers ).Seq() )
        {
            if( area.Collide( t->GetEffectiveShape( l ).get(), 0 ) )
            {
                ( via ? nVias : nTracks )++;
                break;
            }
        }
    }

    if( nTracks + nVias > 0 )
    {
        aNotes.push_back( "warning: " + std::to_string( nTracks ) + " track(s) and " + std::to_string( nVias )
                          + " via(s) are in it already: left there, run_drc lists them (allowed_items)" );
    }

    MoveResponse ignored;
    runCommit(
            [&]( BOARD_COMMIT& aCommit )
            {
                aCommit.Add( zone );
                return std::vector<KIID>();
            },
            wxString::FromUTF8( "Agent: " + aLabel ), ignored );
    keepoutsChanged();

    HISTORY_ENTRY entry;
    entry.label = aLabel;
    entry.itemsAdded.push_back( snapshotItem( zone ) );
    record( std::move( entry ) );
    return zone;
}


HANDLER_RESULT<BoardOutlineResponse> KICADD_HANDLER_PCB::handleBoardOutline( const HANDLER_CONTEXT<BoardOutline>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    const BoardOutline& req = aCtx.Request;
    auto bad = [&]( const std::string& aMsg ) { return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, aMsg ) ); };
    auto nm = []( double aMm ) { return (int) std::llround( aMm * 1e6 ); };
    // the line width: asked, else the old outline's (the width most of its shapes have; beta.24:
    // a polygon redrawn kept 0.05 mm), else Board Setup's for Edge.Cuts
    int lineWidth = b->GetDesignSettings().GetLineThickness( Edge_Cuts );

    if( req.has_line_width() )
    {
        lineWidth = nm( req.line_width() );
    }
    else
    {
        std::map<int, int> widths;

        for( BOARD_ITEM* d : b->Drawings() )
        {
            if( d->Type() == PCB_SHAPE_T && d->GetLayer() == Edge_Cuts && static_cast<PCB_SHAPE*>( d )->GetWidth() > 0 )
                widths[static_cast<PCB_SHAPE*>( d )->GetWidth()]++;
        }

        if( !widths.empty() )
            lineWidth = std::max_element( widths.begin(), widths.end(),
                                          []( const auto& a, const auto& c ) { return a.second < c.second; } )->first;
    }

    if( lineWidth <= 0 )
        lineWidth = 100000;

    // One shape (rect / rounded rect / circle) on Edge.Cuts
    auto makeShape = [&]( const OutlineShape& aShape, const std::string& aWhat, std::string& aErr ) -> PCB_SHAPE*
    {
        if( aShape.rect_size() == 4 && aShape.circle_size() == 0 )
        {
            double x0 = std::min( aShape.rect( 0 ), aShape.rect( 2 ) ), x1 = std::max( aShape.rect( 0 ), aShape.rect( 2 ) );
            double y0 = std::min( aShape.rect( 1 ), aShape.rect( 3 ) ), y1 = std::max( aShape.rect( 1 ), aShape.rect( 3 ) );

            if( x1 - x0 < 1 || y1 - y0 < 1 )
            {
                aErr = aWhat + ": a rect of at least 1 x 1 mm";
                return nullptr;
            }

            if( aShape.corner_radius() < 0 || aShape.corner_radius() * 2 > std::min( x1 - x0, y1 - y0 ) )
            {
                aErr = aWhat + ": the corner radius is at most half the shorter side";
                return nullptr;
            }

            PCB_SHAPE* s = new PCB_SHAPE( b, SHAPE_T::RECTANGLE );
            s->SetStart( VECTOR2I( nm( x0 ), nm( y0 ) ) );
            s->SetEnd( VECTOR2I( nm( x1 ), nm( y1 ) ) );
            s->SetCornerRadius( nm( aShape.corner_radius() ) );
            s->SetLayer( Edge_Cuts );
            s->SetWidth( lineWidth );
            return s;
        }

        if( aShape.circle_size() == 3 && aShape.rect_size() == 0 )
        {
            if( aShape.circle( 2 ) < 0.5 )
            {
                aErr = aWhat + ": a circle of at least 0.5 mm";
                return nullptr;
            }

            PCB_SHAPE* s = new PCB_SHAPE( b, SHAPE_T::CIRCLE );
            VECTOR2I   c( nm( aShape.circle( 0 ) ), nm( aShape.circle( 1 ) ) );
            s->SetCenter( c );
            s->SetEnd( c + VECTOR2I( nm( aShape.circle( 2 ) / 2 ), 0 ) );
            s->SetLayer( Edge_Cuts );
            s->SetWidth( lineWidth );
            return s;
        }

        aErr = aWhat + ": rect [x0, y0, x1, y1] (corner_radius), circle [cx, cy, diameter] or polygon [[x, y, r?], ...], in mm";
        return nullptr;
    };

    // A polygon with rounded corners: its lines and arcs on Edge.Cuts
    auto makePolygon = [&]( const OutlineShape& aShape, const std::string& aWhat, std::string& aErr,
                            std::vector<PCB_SHAPE*>& aInto ) -> bool
    {
        const int n = aShape.polygon_size();

        if( n < 3 || aShape.rect_size() || aShape.circle_size() )
        {
            aErr = aWhat + ": polygon is 3 or more corners [[x, y], [x, y, r], ...] (r rounds that corner), alone";
            return false;
        }

        std::vector<VECTOR2D> v;

        for( const OutlineVertex& p : aShape.polygon() )
            v.emplace_back( p.x() * 1e6, p.y() * 1e6 );

        // each corner: where its rounding starts and ends along the two sides, and its middle
        struct CORNER { VECTOR2D in, out, mid; bool round; };
        std::vector<CORNER> c( n );

        for( int i = 0; i < n; ++i )
        {
            const VECTOR2D& prev = v[( i + n - 1 ) % n];
            const VECTOR2D& next = v[( i + 1 ) % n];
            const double    r = aShape.polygon( i ).r() * 1e6;
            VECTOR2D        u1 = prev - v[i], u2 = next - v[i];

            if( u1.EuclideanNorm() < 1e4 || u2.EuclideanNorm() < 1e4 )
            {
                aErr = aWhat + ": corner " + std::to_string( i + 1 ) + " is on the one before it";
                return false;
            }

            const double l1 = u1.EuclideanNorm(), l2 = u2.EuclideanNorm();
            u1 = u1 / l1;
            u2 = u2 / l2;
            const double phi = std::acos( std::clamp( u1.x * u2.x + u1.y * u2.y, -1.0, 1.0 ) );

            if( r < 0 )
            {
                aErr = aWhat + ": corner " + std::to_string( i + 1 ) + "'s r is not negative";
                return false;
            }

            if( r == 0 || phi > M_PI - 1e-6 )   // sharp, or no corner (a straight run)
            {
                c[i] = { v[i], v[i], v[i], false };
                continue;
            }

            if( phi < 1e-6 )
            {
                aErr = aWhat + ": corner " + std::to_string( i + 1 ) + " turns straight back";
                return false;
            }

            const double d = r / std::tan( phi / 2 );

            if( d > l1 / 2 + 1 || d > l2 / 2 + 1 )
            {
                aErr = aWhat + ": corner " + std::to_string( i + 1 ) + "'s r " + mm4( r / 1e6 ) + " needs "
                       + mm4( d / 1e6 ) + " mm of each side, more than half a side";
                return false;
            }

            VECTOR2D bis = u1 + u2;
            bis = bis / bis.EuclideanNorm();
            c[i] = { v[i] + u1 * d, v[i] + u2 * d, v[i] + bis * ( r / std::sin( phi / 2 ) - r ), true };
        }

        auto toI = []( const VECTOR2D& aP ) { return VECTOR2I( KiROUND( aP.x ), KiROUND( aP.y ) ); };

        for( int i = 0; i < n; ++i )
        {
            const CORNER& a = c[i];
            const CORNER& b = c[( i + 1 ) % n];

            if( a.round )
            {
                PCB_SHAPE* arc = new PCB_SHAPE( board(), SHAPE_T::ARC );
                arc->SetArcGeometry( toI( a.in ), toI( a.mid ), toI( a.out ) );
                arc->SetLayer( Edge_Cuts );
                arc->SetWidth( lineWidth );
                aInto.push_back( arc );
            }

            if( ( b.in - a.out ).EuclideanNorm() > 1000 )
            {
                PCB_SHAPE* line = new PCB_SHAPE( board(), SHAPE_T::SEGMENT );
                line->SetStart( toI( a.out ) );
                line->SetEnd( toI( b.in ) );
                line->SetLayer( Edge_Cuts );
                line->SetWidth( lineWidth );
                aInto.push_back( line );
            }
        }

        return true;
    };

    std::vector<std::unique_ptr<PCB_SHAPE>> shapes;
    std::vector<size_t>                     pieces;   // how many shapes each of outline, cut-outs ... is
    std::string                             err;

    auto addShape = [&]( const OutlineShape& aShape, const std::string& aWhat ) -> bool
    {
        if( aShape.polygon_size() )
        {
            std::vector<PCB_SHAPE*> made;
            bool                    ok = makePolygon( aShape, aWhat, err, made );

            for( PCB_SHAPE* m : made )
                shapes.emplace_back( m );

            pieces.push_back( made.size() );
            return ok;
        }

        PCB_SHAPE* s = makeShape( aShape, aWhat, err );

        if( s )
        {
            shapes.emplace_back( s );
            pieces.push_back( 1 );
        }

        return s != nullptr;
    };

    if( req.has_outline() )
    {
        if( !addShape( req.outline(), "outline" ) )
            return bad( err );
    }
    else if( !req.keep_old() )
    {
        return bad( "outline: rect [x0, y0, x1, y1], circle [cx, cy, d] or polygon [[x, y], ...] (keep_old adds cut-outs / holes to the outline there is)" );
    }

    for( int i = 0; i < req.cutouts_size(); ++i )
    {
        if( !addShape( req.cutouts( i ), "cut-out " + std::to_string( i + 1 ) ) )
            return bad( err );
    }

    // The outline as it will be: the new shapes (and the old ones, kept)
    std::vector<PCB_SHAPE*> old;

    for( BOARD_ITEM* item : b->Drawings() )
    {
        if( item->Type() == PCB_SHAPE_T && item->GetLayer() == Edge_Cuts )
            old.push_back( static_cast<PCB_SHAPE*>( item ) );
    }

    SHAPE_POLY_SET              outline, outer;
    std::vector<SHAPE_POLY_SET> cuts;   // the new cut-outs, one each
    BOX2I                       box;

    {
        // the outer shape and the cut-outs as holes in it
        SHAPE_POLY_SET holes;

        // the area piece k (its shapes from aFirst) closes (an outline is drawn as a line:
        // filled for this; a polygon's lines and arcs chained)
        auto polyOf = [&]( size_t aFirst, size_t aCount, SHAPE_POLY_SET& aInto, const std::string& aWhat ) -> bool
        {
            if( aCount == 1 )
            {
                std::unique_ptr<PCB_SHAPE> area( static_cast<PCB_SHAPE*>( shapes[aFirst]->Clone() ) );
                area->SetFilled( true );
                area->SetWidth( 0 );
                area->TransformShapeToPolygon( aInto, Edge_Cuts, 0, ARC_HIGH_DEF, ERROR_INSIDE, true );
                aInto.Simplify();
                return true;
            }

            // copies without the line width (a chain keeps its shapes' width: the box would grow by it)
            std::vector<std::unique_ptr<PCB_SHAPE>> bare;
            std::vector<PCB_SHAPE*>                 chain;

            for( size_t i = aFirst; i < aFirst + aCount; ++i )
            {
                bare.emplace_back( static_cast<PCB_SHAPE*>( shapes[i]->Clone() ) );
                bare.back()->SetWidth( 0 );
                chain.push_back( bare.back().get() );
            }

            if( !ConvertOutlineToPolygon( chain, aInto, ARC_HIGH_DEF, 1000, false, nullptr ) || aInto.OutlineCount() != 1
                || aInto.IsSelfIntersecting() )
            {
                err = aWhat + ": the polygon crosses itself (corners in order round it)";
                return false;
            }

            return true;
        };

        size_t first = 0, k = 0;

        if( req.has_outline() )
        {
            if( !polyOf( 0, pieces[0], outer, "outline" ) )
                return bad( err );

            first = pieces[0];
            k = 1;
        }
        else if( !b->GetBoardPolygonOutlines( outer, false ) || outer.OutlineCount() == 0 )
        {
            return bad( "the board has no closed outline to add to: give outline" );
        }

        for( ; k < pieces.size(); first += pieces[k], ++k )
        {
            if( !polyOf( first, pieces[k], cuts.emplace_back(), "cut-out " + std::to_string( cuts.size() ) ) )
                return bad( err );
        }

        for( const SHAPE_POLY_SET& cut : cuts )
            holes.BooleanAdd( cut );

        outline = outer;

        if( holes.OutlineCount() )
        {
            SHAPE_POLY_SET inside = holes;
            inside.BooleanSubtract( outer );

            if( inside.OutlineCount() )
                return bad( "a cut-out reaches outside the outline" );

            outline.BooleanSubtract( holes );
        }

        box = outer.BBox();
    }

    // Mounting holes: given, and / or at the corners
    struct HOLE { VECTOR2I pos; int drill; bool plated; wxString net; wxString ref; };
    std::vector<HOLE> holes;

    for( const MountingHole& h : req.holes() )
    {
        double d = h.diameter() > 0 ? h.diameter() : 3.2;
        holes.push_back( { VECTOR2I( nm( h.x() ), nm( h.y() ) ), nm( d ), h.plated(), wxString::FromUTF8( h.net() ) } );
    }

    if( req.hole_inset() > 0 )
    {
        int d = nm( req.hole_diameter() > 0 ? req.hole_diameter() : 3.2 ), in = nm( req.hole_inset() );

        if( 2 * in >= box.GetWidth() || 2 * in >= box.GetHeight() )
            return bad( "hole_inset: the board is too small for holes that far in" );

        // to the centre: a hole_inset of half the diameter or less leaves no board beside it
        if( in <= d / 2 )
            return bad( "hole_inset is to the holes' centres (" + mm4( in / 1e6 ) + " mm in): a "
                        + mm4( d / 1e6 ) + " mm hole needs more than " + mm4( d / 2e6 )
                        + " (3 for M3 leaves 1.4 mm of board beside it)" );

        for( const VECTOR2I& c : { VECTOR2I( box.GetLeft() + in, box.GetTop() + in ), VECTOR2I( box.GetRight() - in, box.GetTop() + in ),
                                   VECTOR2I( box.GetRight() - in, box.GetBottom() - in ), VECTOR2I( box.GetLeft() + in, box.GetBottom() - in ) } )
        {
            holes.push_back( { c, d, false, wxString() } );
        }
    }

    for( HOLE& h : holes )
    {
        if( h.drill < 500000 )
            return bad( "a mounting hole of at least 0.5 mm" );

        if( !outline.Contains( h.pos ) )
            return bad( "a hole at " + mm4( h.pos.x / 1e6 ) + "," + mm4( h.pos.y / 1e6 ) + " is not on the board" );

        std::string why;

        if( h.net.IsEmpty() )
            continue;

        NETINFO_ITEM* net = kicadd::FindNetLoose( *b, h.net, &why );

        if( !net )
            return bad( why );

        h.net = net->GetNetname();   // the board's name from here on ("gnd" -> "GND")
    }

    // H1, H2 ...: the next free numbers
    int next = 1;

    for( const FOOTPRINT* fp : b->Footprints() )
    {
        wxString ref = fp->GetReference();
        long     n = 0;

        if( ref.StartsWith( wxS( "H" ) ) && ref.Mid( 1 ).ToLong( &n ) )
            next = std::max( next, (int) n + 1 );
    }

    BoardOutlineResponse out;
    HISTORY_ENTRY        entry;
    std::vector<KIID>    holeIds;
    MoveResponse         ignored;
    auto xy = []( const VECTOR2I& aPos ) { return mm4( aPos.x / 1e6 ) + "," + mm4( aPos.y / 1e6 ); };

    // A hole where a part already has one (a board that has its mounting holes): left out
    holes.erase( std::remove_if( holes.begin(), holes.end(),
                                 [&]( const HOLE& h )
                                 {
                                     for( const FOOTPRINT* fp : b->Footprints() )
                                     {
                                         for( const PAD* pad : fp->Pads() )
                                         {
                                             int theirs = std::max( pad->GetDrillSize().x, pad->GetDrillSize().y );

                                             if( pad->HasHole() && ( pad->GetPosition() - h.pos ).EuclideanNorm() < ( theirs + h.drill ) / 2 )
                                             {
                                                 out.add_problems( "no hole at " + xy( h.pos ) + ": " + fp->GetReference().ToStdString()
                                                                   + " has a hole there already (" + mm4( theirs / 1e6 ) + " mm)" );
                                                 return true;
                                             }
                                         }
                                     }

                                     return false;
                                 } ),
                 holes.end() );

    for( HOLE& h : holes )
        h.ref = wxString::Format( wxS( "H%d" ), next++ );

    // What the new holes and cut-outs run into (DRC says the same, later and in more words)
    auto netsOf = []( const std::set<std::string>& aNets )
    {
        std::string list;
        int         n = 0;

        for( const std::string& net : aNets )
        {
            if( n++ < 6 )
                list += ( list.empty() ? "" : ", " ) + net;
        }

        return list.empty() ? std::string() : " (" + list + ( n > 6 ? ", ..." : "" ) + ")";
    };

    auto count = []( int aTracks, int aVias )
    {
        std::string t = aTracks ? std::to_string( aTracks ) + " track(s)" : std::string();

        if( aVias )
            t += ( t.empty() ? "" : " and " ) + std::to_string( aVias ) + " via(s)";

        return t;
    };

    // the tracks and vias on an area
    auto on = [&]( const std::function<bool( const PCB_TRACK*, const SHAPE* )>& aHit, int& aTracks, int& aVias,
                   std::set<std::string>& aNets )
    {
        for( const PCB_TRACK* track : b->Tracks() )
        {
            std::shared_ptr<SHAPE> shape = track->GetEffectiveShape();

            if( !aHit( track, shape.get() ) )
                continue;

            ( track->Type() == PCB_VIA_T ? aVias : aTracks )++;

            if( track->GetNetCode() > 0 )
                aNets.insert( track->GetNetname().ToStdString() );
        }
    };

    for( const HOLE& h : holes )
    {
        const int    size = h.plated ? KiROUND( h.drill * 1.8 ) : h.drill;
        const int    keep = KiROUND( h.drill * 1.8 ) / 2 + 250000;   // its courtyard
        SHAPE_CIRCLE body( h.pos, size / 2 );
        std::string  parts;
        int          nParts = 0;

        for( FOOTPRINT* fp : b->Footprints() )
        {
            bool hit = false;

            for( PCB_LAYER_ID side : { F_CrtYd, B_CrtYd } )
            {
                const SHAPE_POLY_SET& courtyard = fp->GetCourtyard( side );
                hit = hit || ( courtyard.OutlineCount() && courtyard.Collide( h.pos, keep ) );
            }

            for( const PAD* pad : fp->Pads() )
            {
                for( PCB_LAYER_ID side : { F_Cu, B_Cu } )
                    hit = hit || ( pad->IsOnLayer( side ) && pad->GetEffectiveShape( side )->Collide( &body, 0 ) );
            }

            if( hit && nParts++ < 6 )
                parts += ( parts.empty() ? "" : ", " ) + fp->GetReference().ToStdString();
        }

        if( nParts )
        {
            out.add_problems( h.ref.ToStdString() + " @" + xy( h.pos ) + " is on " + parts + ( nParts > 6 ? ", ..." : "" )
                              + ": move the hole or the part" );
        }

        int                   tracks = 0, vias = 0;
        std::set<std::string> nets;

        on( [&]( const PCB_TRACK* aTrack, const SHAPE* aShape )
            {
                // a plated hole takes the copper of its own net
                return !( h.plated && !h.net.IsEmpty() && aTrack->GetNetname() == h.net ) && aShape->Collide( &body, 0 );
            },
            tracks, vias, nets );

        if( tracks + vias )
        {
            out.add_problems( h.ref.ToStdString() + " @" + xy( h.pos ) + " goes through " + count( tracks, vias ) + netsOf( nets )
                              + ": move the hole, or reroute them" );
        }
    }

    for( size_t i = 0; i < cuts.size(); ++i )
    {
        int                   tracks = 0, vias = 0;
        std::set<std::string> nets;

        on( [&]( const PCB_TRACK*, const SHAPE* aShape ) { return cuts[i].Collide( aShape, 0 ); }, tracks, vias, nets );

        if( tracks + vias )
        {
            out.add_problems( "cut-out " + std::to_string( i + 1 ) + " cuts through " + count( tracks, vias ) + netsOf( nets )
                              + ": reroute them clear of it, or move the cut-out" );
        }
    }

    if( req.has_outline() )
    {
        // what the new outline leaves outside, or cuts at the edge
        BOX2I around = box;
        around.Merge( b->ComputeBoundingBox( false ) );
        around.Inflate( 1000000 );

        SHAPE_POLY_SET off;
        off.NewOutline();
        off.Append( around.GetLeft(), around.GetTop() );
        off.Append( around.GetRight(), around.GetTop() );
        off.Append( around.GetRight(), around.GetBottom() );
        off.Append( around.GetLeft(), around.GetBottom() );
        off.BooleanSubtract( outer );

        int                   tracks = 0, vias = 0;
        std::set<std::string> nets;

        on( [&]( const PCB_TRACK*, const SHAPE* aShape ) { return off.Collide( aShape, 0 ); }, tracks, vias, nets );

        if( tracks + vias )
            out.add_problems( count( tracks, vias ) + netsOf( nets ) + " are outside the new outline, or cross it" );
    }

    // Only holes asked, and they are all there already: nothing to do
    if( shapes.empty() && holes.empty() )
    {
        out.set_width( box.GetWidth() / 1e6 );
        out.set_height( box.GetHeight() / 1e6 );
        out.set_area( outline.Area() / 1e12 );
        return out;
    }

    if( !req.keep_old() )
    {
        for( PCB_SHAPE* s : old )
            entry.itemsRemoved.push_back( snapshotItem( s ) );
    }

    // a new outline: the zones that were the old one (zones create's default) get it too
    std::vector<ZONE*> follow;
    SHAPE_LINE_CHAIN   newChain;

    if( req.has_outline() && !req.keep_old() )
    {
        SHAPE_POLY_SET   before;
        SHAPE_LINE_CHAIN oldChain;

        if( b->GetBoardPolygonOutlines( before, false ) && biggestOutline( before, oldChain )
            && biggestOutline( outer, newChain ) && !sameOutline( oldChain, newChain ) )
        {
            for( ZONE* zone : b->Zones() )
            {
                const SHAPE_POLY_SET* poly = zone->Outline();
                const bool  was = poly->OutlineCount() == 1 && poly->HoleCount( 0 ) == 0 && sameOutline( poly->COutline( 0 ), oldChain );
                std::string what = shortId( zone->m_Uuid ) + " "
                                   + ( zone->GetIsRuleArea() ? std::string( "rule area" ) : zone->GetNetname().ToStdString() ) + " on "
                                   + ( zone->GetLayerSet().count() == 1 ? b->GetLayerName( zone->GetLayerSet().Seq().front() ).ToStdString()
                                                                         : std::to_string( zone->GetLayerSet().count() ) + " layers" );

                if( was && ( !req.has_zones_follow() || req.zones_follow() ) )
                    follow.push_back( zone ), out.add_zones( "followed: " + what );
                else if( was )
                    out.add_zones( "left (zones_follow false): " + what );
                else
                    out.add_zones( "left as it is (its own outline): " + what );
            }
        }
    }

    runCommit(
            [&]( BOARD_COMMIT& aCommit )
            {
                if( !req.keep_old() )
                {
                    for( PCB_SHAPE* s : old )
                        aCommit.Remove( s );
                }

                for( auto& s : shapes )
                {
                    entry.itemsAdded.push_back( snapshotItem( s.get() ) );
                    aCommit.Add( s.release() );
                }

                for( const HOLE& h : holes )
                {
                    FOOTPRINT* fp = new FOOTPRINT( b );
                    char       name[64];
                    std::snprintf( name, sizeof( name ), "MountingHole_%gmm%s", h.drill / 1e6, h.plated ? "_Pad" : "" );
                    fp->SetFPID( LIB_ID( wxEmptyString, wxString::FromUTF8( name ) ) );
                    fp->SetReference( h.ref );
                    fp->SetValue( wxS( "MountingHole" ) );
                    fp->Reference().SetVisible( false );
                    fp->Value().SetVisible( false );
                    fp->SetAttributes( FP_EXCLUDE_FROM_BOM | FP_EXCLUDE_FROM_POS_FILES | FP_BOARD_ONLY );

                    PAD* pad = new PAD( fp );
                    int  size = h.plated ? KiROUND( h.drill * 1.8 ) : h.drill;
                    pad->SetAttribute( h.plated ? PAD_ATTRIB::PTH : PAD_ATTRIB::NPTH );
                    pad->SetShape( PADSTACK::ALL_LAYERS, PAD_SHAPE::CIRCLE );
                    pad->SetSize( PADSTACK::ALL_LAYERS, VECTOR2I( size, size ) );
                    pad->SetDrillShape( PAD_DRILL_SHAPE::CIRCLE );
                    pad->SetDrillSize( VECTOR2I( h.drill, h.drill ) );
                    pad->SetLayerSet( h.plated ? PAD::PTHMask() : PAD::UnplatedHoleMask() );
                    pad->SetNumber( wxString( h.plated ? wxS( "1" ) : wxS( "" ) ) );
                    fp->Add( pad );

                    // a courtyard round it, so nothing is placed on the screw head
                    PCB_SHAPE* crt = new PCB_SHAPE( fp, SHAPE_T::CIRCLE );
                    crt->SetCenter( VECTOR2I( 0, 0 ) );
                    crt->SetEnd( VECTOR2I( std::max( size, KiROUND( h.drill * 1.8 ) ) / 2 + 250000, 0 ) );
                    crt->SetLayer( F_CrtYd );
                    crt->SetWidth( 50000 );
                    fp->Add( crt );

                    fp->SetPosition( h.pos );

                    if( h.plated && !h.net.IsEmpty() )
                        pad->SetNet( b->FindNet( h.net ) );

                    aCommit.Add( fp );
                    holeIds.push_back( fp->m_Uuid );

                    out.add_holes( fp->GetReference().ToStdString() + " @" + mm4( h.pos.x / 1e6 ) + ","
                                   + mm4( h.pos.y / 1e6 ) + " d" + mm4( h.drill / 1e6 )
                                   + ( h.plated ? " plated" + ( h.net.IsEmpty() ? std::string() : " " + h.net.ToStdString() )
                                                : std::string() ) );
                }

                for( ZONE* zone : follow )
                {
                    HISTORY_ENTRY::ITEM_SNAPSHOT was = snapshotItem( zone );
                    aCommit.Modify( zone );
                    zone->Outline()->RemoveAllContours();
                    zone->Outline()->AddOutline( newChain );
                    zone->UnFill();
                    zone->SetNeedRefill( true );
                    entry.itemsChanged.emplace_back( std::move( was ), snapshotItem( zone ) );
                }

                return std::vector<KIID>();
            },
            wxS( "Agent: board outline" ), ignored );

    for( const KIID& id : holeIds )
    {
        if( BOARD_ITEM* item = b->ResolveItem( id, true ); item && item->Type() == PCB_FOOTPRINT_T )
            entry.added.push_back( copyOf( static_cast<FOOTPRINT*>( item ) ) );
    }

    // Headless, the old shapes are ours to delete; the editor's undo owns them otherwise
    if( !editorOwnsUndo() && !req.keep_old() )
    {
        for( PCB_SHAPE* s : old )
            delete s;
    }

    entry.label = req.has_outline() ? "board outline" : "cut-outs / holes";
    out.set_history_label( entry.label );
    out.set_removed_shapes( req.keep_old() ? 0 : (int) old.size() );
    record( std::move( entry ) );

    out.set_width( box.GetWidth() / 1e6 );
    out.set_height( box.GetHeight() / 1e6 );
    out.set_area( outline.Area() / 1e12 );

    // parts (partly) off the new outline
    std::set<KIID> mine( holeIds.begin(), holeIds.end() );

    for( FOOTPRINT* fp : b->Footprints() )
    {
        if( mine.count( fp->m_Uuid ) )
            continue;

        BOX2I fb = fp->GetBoundingBox( false );
        bool  in = outline.Contains( fb.GetOrigin() ) && outline.Contains( fb.GetEnd() )
                  && outline.Contains( VECTOR2I( fb.GetRight(), fb.GetTop() ) )
                  && outline.Contains( VECTOR2I( fb.GetLeft(), fb.GetBottom() ) );

        // ... or on a cut-out
        for( size_t i = 0; in && i < cuts.size(); ++i )
        {
            if( !cuts[i].BBox().Intersects( fb ) )
                continue;

            SHAPE_POLY_SET part;
            part.NewOutline();
            part.Append( fb.GetLeft(), fb.GetTop() );
            part.Append( fb.GetRight(), fb.GetTop() );
            part.Append( fb.GetRight(), fb.GetBottom() );
            part.Append( fb.GetLeft(), fb.GetBottom() );
            part.BooleanIntersection( cuts[i] );
            in = part.OutlineCount() == 0;
        }

        if( !in )
            out.add_outside( fp->GetReference().ToStdString() );
    }

    return out;
}


void KICADD_HANDLER_PCB::setupChanged()
{
    m_context->SetContentModified();
    board()->BuildConnectivity();

    TOOL_MANAGER* mgr = m_context->GetToolManager();

    // as after Board Setup: the layer lists and the canvas redone
    if( auto* frame = mgr ? dynamic_cast<PCB_EDIT_FRAME*>( mgr->GetToolHolder() ) : nullptr )
    {
        frame->OnModify();
        frame->UpdateUserInterface();
        frame->ReCreateLayerBox();
        frame->GetCanvas()->Refresh();
    }
}


HANDLER_RESULT<BoardSetupResponse> KICADD_HANDLER_PCB::handleBoardSetup( const HANDLER_CONTEXT<BoardSetup>& aCtx )
{
    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    const BoardSetup& req = aCtx.Request;
    BoardSetupResponse out;

    if( req.has_stackup() && ( req.stackup() == "list" || req.stackup().empty() ) )
    {
        std::string names;

        for( const std::string& n : kicadd::setup::FabStackups() )
            names += ( names.empty() ? "" : " " ) + n;

        out.set_note( "fab stackups: " + names + "\n" + kicadd::setup::FabStackupSource() );
    }

    const bool fab = req.has_stackup() && !out.note().size();
    const bool change = req.has_copper_layers() || req.has_thickness() || req.has_outer_copper_oz()
                        || req.has_inner_copper_oz() || fab;

    if( change )
    {
        if( std::optional<ApiResponseStatus> wait = busy() )
            return tl::unexpected( *wait );

        kicadd::setup::CHANGE c;

        if( req.has_copper_layers() )   c.copperLayers = req.copper_layers();
        if( req.has_thickness() )       c.thickness = (int) std::llround( req.thickness() * 1e6 );
        if( req.has_outer_copper_oz() ) c.outerOz = req.outer_copper_oz();
        if( req.has_inner_copper_oz() ) c.innerOz = req.inner_copper_oz();
        if( fab )                       c.fab = req.stackup();

        kicadd::setup::STATE before = kicadd::setup::Capture( *b );
        std::string          err;
        std::optional<kicadd::setup::STATE> after = kicadd::setup::Changed( *b, before, c, err );

        if( !after )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, err ) );

        if( !( *after == before ) )
        {
            kicadd::setup::Apply( *b, *after );
            setupChanged();

            char buf[128];
            std::snprintf( buf, sizeof( buf ), "board setup: %s%d layers, %.3g mm",
                           fab ? ( wxString::FromUTF8( req.stackup() ).Upper().ToStdString() + " stackup, " ).c_str() : "",
                           after->copperLayers,
                           after->thickness / 1e6 );

            HISTORY_ENTRY entry;
            entry.label = buf;
            entry.setupBefore = std::make_shared<kicadd::setup::STATE>( before );
            entry.setupAfter = std::make_shared<kicadd::setup::STATE>( *after );
            out.set_history_label( entry.label );
            record( std::move( entry ) );
        }
    }

    kicadd::setup::STATE now = kicadd::setup::Capture( *b );

    if( fab )
    {
        char buf[200];
        std::snprintf( buf, sizeof( buf ), "%s is one of JLCPCB's 1.6 mm stackups; the layers in its table add up "
                       "to %.3f mm (the thickness above). ",
                       wxString::FromUTF8( req.stackup() ).Upper().ToStdString().c_str(), now.thickness / 1e6 );
        out.set_note( buf + kicadd::setup::FabStackupSource() );
        out.set_nominal_thickness( 1.6 );
    }

    out.set_copper_layers( now.copperLayers );
    out.set_thickness( now.thickness / 1e6 );

    for( const std::string& line : kicadd::setup::Describe( now ) )
        out.add_stackup( line );

    return out;
}


HANDLER_RESULT<PdnGeometryResponse> KICADD_HANDLER_PCB::handlePdnGeometry( const HANDLER_CONTEXT<PdnGeometry>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    PdnGeometryResponse out;
    std::string         err = kicadd::PdnGeometry( *b, aCtx.Request, out );

    if( !err.empty() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, err ) );

    return out;
}


HANDLER_RESULT<NetTopologyResponse> KICADD_HANDLER_PCB::handleNetTopology( const HANDLER_CONTEXT<NetTopology>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    b->GetConnectivity()->FlushDeferredRatsnest();

    NetTopologyResponse out;
    std::string         err = kicadd::NetTopology( *b, aCtx.Request, out );

    if( !err.empty() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, err ) );

    return out;
}


HANDLER_RESULT<ImpedanceResponse> KICADD_HANDLER_PCB::handleImpedance( const HANDLER_CONTEXT<Impedance>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    const Impedance& req = aCtx.Request;
    auto bad = [&]( const std::string& aMsg ) { return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, aMsg ) ); };

    if( req.z() < 0 || req.z_diff() < 0 || ( req.has_width() && req.width() <= 0 ) || ( req.has_gap() && req.gap() <= 0 ) )
        return bad( "impedances (ohm) and lengths (mm) are above 0" );

    if( req.z() > 0 && req.z_diff() > 0 )
        return bad( "z (a track) or z_diff (a pair), one at a time" );

    if( req.z_diff() > 0 && req.has_width() && req.has_gap() )
        return bad( "z_diff works out the width at gap, or the gap at width: give one of them" );

    if( req.has_ground_gap() && ( req.ground_gap() <= 0 || req.z_diff() > 0 || req.has_gap() ) )
        return bad( "ground_gap (mm, above 0) is for a single track (z, or width): coplanar with ground for pairs is not "
                    "worked out (the ground beside a pair lowers its Zdiff a little more)" );

    if( req.z() <= 0 && req.z_diff() <= 0 && !req.has_width() )
        return bad( "z (a track's width for this impedance), z_diff (a pair's), or width (and gap) to have its "
                    "impedance worked out" );

    std::vector<PCB_LAYER_ID> layers;

    for( const std::string& name : req.layers() )
    {
        int id = b->GetLayerID( wxString::FromUTF8( name ) );

        if( id < 0 || !IsCopperLayer( id ) || !b->GetEnabledLayers().Contains( (PCB_LAYER_ID) id ) )
            return bad( name + " is not a copper layer of this board" );

        layers.push_back( (PCB_LAYER_ID) id );
    }

    if( layers.empty() )
    {
        for( PCB_LAYER_ID l : LSET::AllCuMask( b->GetCopperLayerCount() ).CuStack() )
            layers.push_back( l );
    }

    ImpedanceResponse out;

    for( PCB_LAYER_ID l : layers )
    {
        ImpedanceLayer* o = out.add_layers();
        o->set_layer( LSET::Name( l ).ToStdString() );

        std::string                                  err;
        std::optional<kicadd::impedance::LAYER_LINE> line = kicadd::impedance::Line( *b, l, err );

        if( !line )
        {
            o->set_error( err );
            continue;
        }

        o->set_geometry( kicadd::impedance::Describe( *line ) );

        for( PCB_LAYER_ID p : kicadd::impedance::WithoutZone( *b, line->planes ) )
            o->add_unpoured_planes( LSET::Name( p ).ToStdString() );

        const double          width = req.width() * 1e-3, gap = ( req.has_gap() ? req.gap() : 0.2 ) * 1e-3;
        kicadd::zcalc::RESULT r;

        if( req.has_ground_gap() )
        {
            if( !line->line.microstrip )
            {
                o->set_error( "coplanar with ground: an outer layer over its plane only" );
                continue;
            }

            r = req.z() > 0 ? kicadd::zcalc::CpwgWidth( line->line, req.z(), req.ground_gap() * 1e-3 )
                            : kicadd::zcalc::Cpwg( line->line, width, req.ground_gap() * 1e-3 );
        }
        else if( req.z() > 0 )
            r = kicadd::zcalc::Width( line->line, req.z() );
        else if( req.z_diff() > 0 )
            r = req.has_width() ? kicadd::zcalc::PairGap( line->line, req.z_diff(), width )
                                : kicadd::zcalc::PairWidth( line->line, req.z_diff(), gap );
        else
            r = req.has_gap() ? kicadd::zcalc::Pair( line->line, width, gap ) : kicadd::zcalc::Single( line->line, width );

        if( !r.ok )
        {
            o->set_error( r.error );
            continue;
        }

        o->set_width( kicadd::impedance::Mm( r.width ) );
        o->set_gap( kicadd::impedance::Mm( r.gap ) );
        o->set_z( r.z );
        o->set_delay( r.delay );
    }

    std::string planes;
    kicadd::impedance::Planes( *b, &planes );
    out.set_note( planes + "\n" + kicadd::impedance::Source( *b ) );
    return out;
}


// ---- Co-pilot state for the web view (phase 4 item 2) ---------------------------------------

namespace
{

void packCopilot( int64_t aSince, int aLimit, CopilotState& aOut )
{
    const kicadd::COPILOT& c = kicadd::COPILOT::Get();
    const auto&            events = c.Events();

    aOut.set_paused( c.Paused() );
    aOut.set_requests( c.Requests() );
    aOut.set_edits( c.EditCount() );
    aOut.set_refused( c.RefusedCount() );
    aOut.set_added( c.EventsAdded() );
    aOut.set_last_type( c.LastType().ToStdString() );
    aOut.set_last_ms( c.LastRequest().IsValid() ? c.LastRequest().GetValue().GetValue() : 0 );

    // the newest aLimit of those added after aSince (the last one again when it was repeated)
    int64_t fresh = std::min<int64_t>( (int64_t) events.size(), c.EventsAdded() - aSince );

    if( aSince <= 0 || fresh < 1 )
        fresh = aSince <= 0 ? (int64_t) events.size() : ( events.empty() ? 0 : 1 );

    fresh = std::min<int64_t>( fresh, aLimit > 0 ? aLimit : 20 );

    for( size_t i = events.size() - fresh; i < events.size(); ++i )
    {
        CopilotEvent* e = aOut.add_events();
        e->set_when_ms( events[i].when.GetValue().GetValue() );
        e->set_kind( (int) events[i].kind );
        e->set_text( events[i].text.ToStdString( wxConvUTF8 ) );
        e->set_repeat( events[i].repeat );
    }
}

} // namespace


HANDLER_RESULT<CopilotState> KICADD_HANDLER_PCB::handleGetCopilot( const HANDLER_CONTEXT<GetCopilot>& aCtx )
{
    CopilotState out;
    packCopilot( aCtx.Request.since(), aCtx.Request.limit(), out );
    out.set_desktop( editorOwnsUndo() );
    return out;
}


HANDLER_RESULT<CopilotState> KICADD_HANDLER_PCB::handleSetCopilotPaused( const HANDLER_CONTEXT<SetCopilotPaused>& aCtx )
{
    wxString who = aCtx.Request.who().empty() ? wxString( wxS( "a viewer" ) ) : wxString::FromUTF8( aCtx.Request.who() );
    kicadd::COPILOT::Get().SetPaused( aCtx.Request.paused(), who );

    CopilotState out;
    packCopilot( 0, 20, out );
    return out;
}


// ---------------------------------------------------------------------------------------------
// board_transform (beta.15 A1): the whole board moved, as one undoable edit

std::vector<BOARD_ITEM*> KICADD_HANDLER_PCB::topLevelItems() const
{
    BOARD*                   b = board();
    std::vector<BOARD_ITEM*> items;

    auto take = [&]( BOARD_ITEM* aItem )
    {
        if( !aItem->GetParentGroup() )
            items.push_back( aItem );
    };

    for( FOOTPRINT* fp : b->Footprints() )
        take( fp );

    for( PCB_TRACK* t : b->Tracks() )
        take( t );

    for( ZONE* z : b->Zones() )
        take( z );

    for( BOARD_ITEM* d : b->Drawings() )
        take( d );

    for( PCB_GROUP* g : b->Groups() )
        take( g );

    for( PCB_GENERATOR* g : b->Generators() )
        take( g );

    return items;
}


namespace
{

/// Modify aItem in aCommit before it moves: a group with all it holds.
void stageMove( BOARD_COMMIT& aCommit, BOARD_ITEM* aItem )
{
    if( aItem->Type() == PCB_GROUP_T || aItem->Type() == PCB_GENERATOR_T )
        aCommit.Modify( aItem, nullptr, RECURSE_MODE::RECURSE );
    else
        aCommit.Modify( aItem );
}


/// The outline's box, or every item's when there is no outline.
BOX2I boardBox( const BOARD* aBoard )
{
    BOX2I box = aBoard->GetBoardEdgesBoundingBox();

    if( box.GetWidth() <= 0 || box.GetHeight() <= 0 )
        box = aBoard->ComputeBoundingBox( false );

    return box;
}


void putBox( google::protobuf::RepeatedField<double>* aOut, const BOX2I& aBox )
{
    for( int v : { aBox.GetLeft(), aBox.GetTop(), aBox.GetRight(), aBox.GetBottom() } )
        aOut->Add( std::round( v / 1e3 ) / 1e3 );
}

} // namespace


std::vector<kicadd::placement::SAVED> KICADD_HANDLER_PCB::m_placements;


HANDLER_RESULT<PlacementResponse> KICADD_HANDLER_PCB::handlePlacement( const HANDLER_CONTEXT<Placement>& aCtx )
{
    namespace pl = kicadd::placement;

    const Placement&  req = aCtx.Request;
    PlacementResponse out;
    BOARD*            b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    if( !req.save().empty() + !req.restore().empty() + !req.drop().empty() > 1 )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "save, restore or drop: one of them" ) );

    // another board was opened since: none of its parts is here
    std::unordered_map<KIID, FOOTPRINT*> byId;

    for( FOOTPRINT* fp : b->Footprints() )
        byId[fp->m_Uuid] = fp;

    std::erase_if( m_placements, [&]( const pl::SAVED& s )
                   { return std::none_of( s.poses.begin(), s.poses.end(), [&]( const auto& p ) { return byId.count( p.first ) > 0; } ); } );

    auto named = [&]( const std::string& aName )
    { return std::find_if( m_placements.begin(), m_placements.end(), [&]( const pl::SAVED& s ) { return s.name == aName; } ); };

    auto unknown = [&]( const std::string& aName )
    {
        std::string names;

        for( const pl::SAVED& s : m_placements )
            names += ( names.empty() ? "" : ", " ) + s.name;

        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no placement \"" + aName + "\"; "
                                          + ( names.empty() ? std::string( "none is kept" ) : "kept: " + names ) ) );
    };

    if( !req.save().empty() )
    {
        if( b->Footprints().empty() )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no parts on the board" ) );

        if( auto it = named( req.save() ); it != m_placements.end() )
        {
            m_placements.erase( it );
            out.set_replaced( true );
        }

        if( m_placements.size() >= MAX_PLACEMENTS )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, std::to_string( MAX_PLACEMENTS )
                                              + " placements are kept already: drop one first" ) );

        m_placements.push_back( { req.save(), pl::Take( *b ) } );
    }
    else if( !req.drop().empty() )
    {
        auto it = named( req.drop() );

        if( it == m_placements.end() )
            return unknown( req.drop() );

        m_placements.erase( it );
    }
    else if( !req.restore().empty() )
    {
        if( std::optional<ApiResponseStatus> wait = busy() )
            return tl::unexpected( *wait );

        auto it = named( req.restore() );

        if( it == m_placements.end() )
            return unknown( req.restore() );

        const pl::POSES&        poses = it->poses;
        std::vector<FOOTPRINT*> targets;

        for( const auto& [id, pose] : poses )
        {
            auto on = byId.find( id );

            if( on == byId.end() )
                out.add_gone( pose.ref );
            else if( pose.At( *on->second ) )
                continue;
            else if( on->second->IsLocked() )
                out.add_locked( on->second->GetReference().ToStdString() );
            else
                targets.push_back( on->second );
        }

        for( const FOOTPRINT* fp : b->Footprints() )
        {
            if( !poses.count( fp->m_Uuid ) )
                out.add_added( fp->GetReference().ToStdString() );
        }

        // the copper drawn for where the parts are now would stay behind
        std::set<const PCB_TRACK*>         attached;
        std::set<std::string>              nets;
        std::shared_ptr<CONNECTIVITY_DATA> conn = b->GetConnectivity();

        for( const FOOTPRINT* fp : targets )
        {
            for( const PAD* pad : fp->Pads() )
            {
                for( const PCB_TRACK* t : conn->GetConnectedTracks( pad ) )
                {
                    attached.insert( t );
                    nets.insert( t->GetNetname().ToStdString() );
                }
            }
        }

        out.set_tracks( (int) attached.size() );

        for( const std::string& n : nets )
            out.add_nets( n );

        if( !attached.empty() && !req.force() )
        {
            out.set_refused( true );
        }
        else if( !targets.empty() )
        {
            HISTORY_ENTRY entry;
            entry.label = "placement \"" + req.restore() + "\" restored (" + std::to_string( targets.size() ) + " parts)";

            for( const FOOTPRINT* fp : targets )
                entry.before.push_back( stateOf( fp, false, true ) );

            applyFootprintEdit( targets, [&]( FOOTPRINT* fp ) { pl::Put( *fp, poses.at( fp->m_Uuid ) ); },
                                wxString::FromUTF8( "Agent: " + entry.label ), *out.mutable_edit() );
            notePairOrder( targets, *out.mutable_edit() );

            for( const FOOTPRINT* fp : targets )
                entry.after.push_back( stateOf( fp, false, true ) );

            out.mutable_edit()->set_history_label( entry.label );
            record( std::move( entry ) );
        }
    }

    auto list = [&]( const std::string& aName, const pl::POSES* aPoses )
    {
        const pl::NUMBERS n = pl::Measure( *b, aPoses );
        PlacementInfo*    i = out.add_list();
        i->set_name( aName );
        i->set_parts( n.parts );
        i->set_off( n.off );
        i->set_wire_mm( n.wire );
        i->set_crossings( n.crossings );
        i->set_overlaps( n.overlaps );

        for( const std::string& s : n.overlapping )
            i->add_overlapping( s );

        for( const FOOTPRINT* fp : b->Footprints() )
        {
            if( !aPoses )
                break;

            auto p = aPoses->find( fp->m_Uuid );
            i->set_differs( i->differs() + ( p != aPoses->end() && !p->second.At( *fp ) ) );
        }
    };

    list( "", nullptr );

    for( const pl::SAVED& s : m_placements )
        list( s.name, &s.poses );

    return out;
}


HANDLER_RESULT<BoardTransformResponse>
KICADD_HANDLER_PCB::handleBoardTransform( const HANDLER_CONTEXT<BoardTransform>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    const BoardTransform& req = aCtx.Request;
    auto bad = [&]( const std::string& aMsg ) { return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, aMsg ) ); };
    const BOX2I box = boardBox( b );
    VECTOR2I    shift;

    if( req.center_on_sheet() )
    {
        if( req.dx() != 0 || req.dy() != 0 )
            return bad( "dx / dy or center_on_sheet, not both" );

        const PAGE_INFO& page = b->GetPageSettings();
        VECTOR2I centre( page.GetWidthIU( pcbIUScale.IU_PER_MILS ) / 2, page.GetHeightIU( pcbIUScale.IU_PER_MILS ) / 2 );
        VECTOR2I d = centre - box.GetCenter();
        // to the nearest mm: round coordinates stay round
        shift = VECTOR2I( (int) std::llround( d.x / 1e6 ) * 1000000, (int) std::llround( d.y / 1e6 ) * 1000000 );
    }
    else
    {
        if( std::abs( req.dx() ) > 2000 || std::abs( req.dy() ) > 2000 )
            return bad( "dx / dy are mm, at most 2000" );

        shift = VECTOR2I( (int) std::llround( req.dx() * 1e6 ), (int) std::llround( req.dy() * 1e6 ) );
    }

    BoardTransformResponse out;
    std::vector<BOARD_ITEM*> items = topLevelItems();

    // what moves, counted once each (a group's members too)
    std::function<void( BOARD_ITEM* )> count = [&]( BOARD_ITEM* aItem )
    {
        switch( aItem->Type() )
        {
        case PCB_FOOTPRINT_T: out.set_footprints( out.footprints() + 1 ); break;
        case PCB_TRACE_T:
        case PCB_ARC_T:       out.set_tracks( out.tracks() + 1 ); break;
        case PCB_VIA_T:       out.set_vias( out.vias() + 1 ); break;
        case PCB_ZONE_T:      out.set_zones( out.zones() + 1 ); break;
        case PCB_GROUP_T:
        case PCB_GENERATOR_T:
            out.set_groups( out.groups() + 1 );

            for( EDA_ITEM* m : static_cast<PCB_GROUP*>( aItem )->GetItems() )
                count( static_cast<BOARD_ITEM*>( m ) );

            break;
        default:              out.set_drawings( out.drawings() + 1 ); break;
        }
    };

    for( BOARD_ITEM* item : items )
        count( item );

    out.set_dx( shift.x / 1e6 );
    out.set_dy( shift.y / 1e6 );
    putBox( out.mutable_box_before(), box );
    BOX2I after = box;
    after.Move( shift );
    putBox( out.mutable_box_after(), after );

    const PAGE_INFO& page = b->GetPageSettings();
    BOX2I sheet( VECTOR2I( 0, 0 ), VECTOR2I( page.GetWidthIU( pcbIUScale.IU_PER_MILS ), page.GetHeightIU( pcbIUScale.IU_PER_MILS ) ) );

    if( !sheet.Contains( after ) )
        out.add_notes( "the board is (partly) off the page after this (" + mm4( sheet.GetWidth() / 1e6 ) + " x "
                       + mm4( sheet.GetHeight() / 1e6 ) + " mm)" );

    BOARD_DESIGN_SETTINGS& bds = b->GetDesignSettings();
    UNCONNECTED before = unconnectedNow( b, m_deferMinPads );
    out.set_unconnected_before( before.count );

    if( shift == VECTOR2I( 0, 0 ) )
    {
        out.add_notes( "nothing to move: the shift is 0" );
        return out;
    }

    if( req.dry_run() )
        return out;

    HISTORY_ENTRY entry;
    entry.shift = shift;

    for( BOARD_ITEM* item : items )
        entry.shifted.push_back( { item->m_Uuid, item->GetPosition() } );

    if( bds.GetAuxOrigin() != VECTOR2I( 0, 0 ) )
        entry.auxOriginBefore = bds.GetAuxOrigin();

    if( bds.GetGridOrigin() != VECTOR2I( 0, 0 ) )
        entry.gridOriginBefore = bds.GetGridOrigin();

    runCommit(
            [&]( BOARD_COMMIT& aCommit )
            {
                for( BOARD_ITEM* item : items )
                {
                    stageMove( aCommit, item );
                    item->Move( shift );
                }

                return std::vector<KIID>();
            },
            wxS( "Agent: board moved" ), *out.mutable_result() );

    if( entry.auxOriginBefore )
    {
        bds.SetAuxOrigin( *entry.auxOriginBefore + shift );
        out.add_notes( "the drill / place origin moved with it" );
    }

    if( entry.gridOriginBefore )
    {
        bds.SetGridOrigin( *entry.gridOriginBefore + shift );
        out.add_notes( "the grid origin moved with it" );
    }

    char label[96];
    std::snprintf( label, sizeof( label ), "board moved by %s, %s mm", mm4( shift.x / 1e6 ).c_str(), mm4( shift.y / 1e6 ).c_str() );
    entry.label = label;
    out.mutable_result()->set_history_label( entry.label );

    if( out.result().unconnected() != before.count )
        out.add_notes( "the unrouted count changed (" + std::to_string( before.count ) + " -> "
                       + std::to_string( out.result().unconnected() ) + "): something did not move with the rest; undo" );

    record( std::move( entry ) );
    return out;
}


bool KICADD_HANDLER_PCB::applyShift( const HISTORY_ENTRY& aEntry, bool aUndo, MoveResponse& aOut )
{
    BOARD*         b = board();
    const VECTOR2I d = aUndo ? -aEntry.shift : aEntry.shift;
    std::vector<BOARD_ITEM*> todo;
    int already = 0, changed = 0;

    for( const HISTORY_ENTRY::SHIFTED& s : aEntry.shifted )
    {
        BOARD_ITEM* item = b->ResolveItem( s.id, true );
        VECTOR2I    expect = aUndo ? s.before + aEntry.shift : s.before;

        if( !item )
            continue;
        else if( item->GetPosition() == expect + d )
            already++;
        else if( item->GetPosition() == expect )
            todo.push_back( item );
        else
            changed++;   // moved since: shifted all the same, so the board stays together
    }

    if( changed )
    {
        for( const HISTORY_ENTRY::SHIFTED& s : aEntry.shifted )
        {
            BOARD_ITEM* item = b->ResolveItem( s.id, true );
            VECTOR2I    expect = aUndo ? s.before + aEntry.shift : s.before;

            if( item && item->GetPosition() != expect && item->GetPosition() != expect + d )
                todo.push_back( item );
        }

        aOut.add_notes( std::to_string( changed ) + " item(s) moved since: moved back by the same amount" );
    }

    aOut.set_already_there( already );

    if( todo.empty() )
        return false;

    runCommit(
            [&]( BOARD_COMMIT& aCommit )
            {
                for( BOARD_ITEM* item : todo )
                {
                    stageMove( aCommit, item );
                    item->Move( d );
                }

                return std::vector<KIID>();
            },
            wxString::FromUTF8( std::string( "Agent: " ) + ( aUndo ? "undo " : "redo " ) + aEntry.label ), aOut );

    BOARD_DESIGN_SETTINGS& bds = b->GetDesignSettings();

    if( aEntry.auxOriginBefore )
        bds.SetAuxOrigin( *aEntry.auxOriginBefore + ( aUndo ? VECTOR2I( 0, 0 ) : aEntry.shift ) );

    if( aEntry.gridOriginBefore )
        bds.SetGridOrigin( *aEntry.gridOriginBefore + ( aUndo ? VECTOR2I( 0, 0 ) : aEntry.shift ) );

    return true;
}


// ---------------------------------------------------------------------------------------------
// pcb_text (beta.15 A3): board-level texts listed, added, changed, removed

namespace
{



void describeText( const PCB_TEXT* aText, PcbTextItem* aOut )
{
    aOut->set_id( shortId( aText->m_Uuid ) );
    aOut->set_text( aText->GetText().ToStdString() );
    wxString shown = aText->GetShownText( FOR_GUI );

    if( shown != aText->GetText() )
        aOut->set_shown( shown.ToStdString() );

    aOut->set_x( std::round( aText->GetPosition().x / 1e3 ) / 1e3 );
    aOut->set_y( std::round( aText->GetPosition().y / 1e3 ) / 1e3 );
    aOut->set_layer( aText->GetBoard() ? aText->GetBoard()->GetLayerName( aText->GetLayer() ).ToStdString()
                                       : LSET::Name( aText->GetLayer() ).ToStdString() );
    aOut->set_size( std::round( aText->GetTextHeight() / 1e3 ) / 1e3 );
    aOut->set_thickness( std::round( aText->GetTextThickness() / 1e3 ) / 1e3 );
    aOut->set_angle( aText->GetTextAngle().AsDegrees() );
    aOut->set_justify( aText->GetHorizJustify() == GR_TEXT_H_ALIGN_LEFT    ? "left"
                       : aText->GetHorizJustify() == GR_TEXT_H_ALIGN_RIGHT ? "right"
                                                                           : "center" );
    aOut->set_locked( aText->IsLocked() );
    aOut->set_mirrored( aText->IsMirrored() );
}


/// Two copies of a board item that are the same (an item as an undo entry left it).
bool sameItem( const BOARD_ITEM& aA, const BOARD_ITEM& aB )
{
    return aA.Type() == aB.Type() && aA.GetLayer() == aB.GetLayer() && aA.IsLocked() == aB.IsLocked() && aA == aB;
}

} // namespace


namespace
{

/// what a board drawing is, as pcb_shapes names it ("" for what it does not handle)
std::string drawingKind( const BOARD_ITEM* aItem )
{
    if( aItem->Type() == PCB_TEXT_T )
        return "text";

    if( aItem->Type() == PCB_TEXTBOX_T )
        return "textbox";

    if( aItem->Type() != PCB_SHAPE_T )
        return "";

    switch( static_cast<const PCB_SHAPE*>( aItem )->GetShape() )
    {
    case SHAPE_T::SEGMENT:   return "line";
    case SHAPE_T::RECTANGLE: return "rect";
    case SHAPE_T::ARC:       return "arc";
    case SHAPE_T::CIRCLE:    return "circle";
    case SHAPE_T::POLY:      return "poly";
    case SHAPE_T::BEZIER:    return "bezier";
    default:                 return "ellipse";
    }
}


double mmOf( int aNm )
{
    return std::round( aNm / 1e3 ) / 1e3;
}


void describeShape( const PCB_SHAPE* aShape, PcbShapeItem* aOut )
{
    aOut->set_id( shortId( aShape->m_Uuid ) );
    aOut->set_kind( drawingKind( aShape ) );
    aOut->set_layer( aShape->GetBoard() ? aShape->GetBoard()->GetLayerName( aShape->GetLayer() ).ToStdString()
                                        : LSET::Name( aShape->GetLayer() ).ToStdString() );

    auto pt = [&]( const VECTOR2I& aP )
    {
        aOut->add_points( mmOf( aP.x ) );
        aOut->add_points( mmOf( aP.y ) );
    };

    switch( aShape->GetShape() )
    {
    case SHAPE_T::SEGMENT:
        pt( aShape->GetStart() );
        pt( aShape->GetEnd() );
        break;

    case SHAPE_T::RECTANGLE:
        pt( aShape->GetStart() );
        pt( aShape->GetEnd() );

        if( aShape->Type() == PCB_SHAPE_T && aShape->GetCornerRadius() > 0 )
            aOut->set_corner_radius( mmOf( aShape->GetCornerRadius() ) );

        break;

    case SHAPE_T::ARC:
        pt( aShape->GetStart() );
        pt( aShape->GetArcMid() );
        pt( aShape->GetEnd() );
        break;

    case SHAPE_T::CIRCLE:
        pt( aShape->GetCenter() );
        aOut->set_radius( mmOf( aShape->GetRadius() ) );
        break;

    case SHAPE_T::POLY:
        if( aShape->GetPolyShape().OutlineCount() > 0 )
        {
            const SHAPE_LINE_CHAIN& chain = aShape->GetPolyShape().COutline( 0 );

            for( int i = 0; i < chain.PointCount(); ++i )
                pt( chain.CPoint( i ) );
        }

        break;

    case SHAPE_T::BEZIER:
        pt( aShape->GetStart() );
        pt( aShape->GetBezierC1() );
        pt( aShape->GetBezierC2() );
        pt( aShape->GetEnd() );
        break;

    default:
        pt( aShape->GetStart() );
        pt( aShape->GetEnd() );
        break;
    }

    aOut->set_width( mmOf( aShape->GetWidth() ) );
    aOut->set_fill( aShape->IsSolidFill() );
    aOut->set_locked( aShape->IsLocked() );

    if( aShape->Type() == PCB_TEXTBOX_T )
        aOut->set_text( static_cast<const PCB_TEXTBOX*>( aShape )->GetText().ToStdString() );
}


} // namespace


HANDLER_RESULT<PcbTextResponse> KICADD_HANDLER_PCB::handlePcbText( const HANDLER_CONTEXT<PcbText>& aCtx )
{
    if( std::optional<ApiResponseStatus> wait = busy() )
        return tl::unexpected( *wait );

    BOARD* b = board();

    if( !b )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no board loaded" ) );

    const PcbText& req = aCtx.Request;
    auto bad = [&]( const std::string& aMsg ) { return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, aMsg ) ); };
    auto nm = []( double aMm ) { return (int) std::llround( aMm * 1e6 ); };
    PcbTextResponse out;

    std::vector<PCB_TEXT*>   texts;
    std::vector<BOARD_ITEM*> drawings;   // texts, shapes and text boxes: what pcb_shapes handles

    for( BOARD_ITEM* item : b->Drawings() )
    {
        if( item->Type() == PCB_TEXT_T )
            texts.push_back( static_cast<PCB_TEXT*>( item ) );
        else if( item->Type() == PCB_TEXTBOX_T )
            out.set_textboxes( out.textboxes() + 1 );

        if( !drawingKind( item ).empty() )
            drawings.push_back( item );
    }

    // the selection: area, layer(s), kinds
    std::optional<BOX2I>   area;
    std::set<PCB_LAYER_ID> onLayers;
    std::set<std::string>  kinds;

    if( req.area_size() )
    {
        if( req.area_size() != 4 )
            return bad( "area is [x0, y0, x1, y1] mm" );

        VECTOR2I p0( nm( std::min( req.area( 0 ), req.area( 2 ) ) ), nm( std::min( req.area( 1 ), req.area( 3 ) ) ) );
        VECTOR2I p1( nm( std::max( req.area( 0 ), req.area( 2 ) ) ), nm( std::max( req.area( 1 ), req.area( 3 ) ) ) );
        area = BOX2I( p0, p1 - p0 );
    }

    std::vector<std::string> layerNames( req.layers().begin(), req.layers().end() );

    if( !req.layer().empty() )
        layerNames.push_back( req.layer() );

    for( const std::string& name : layerNames )
    {
        PCB_LAYER_ID layer = fieldLayer( b, nullptr, name );

        if( layer == UNDEFINED_LAYER )
            return bad( "no layer " + name );

        onLayers.insert( layer );
    }

    static const std::set<std::string> knownKinds = { "line", "arc", "circle", "rect", "poly", "bezier", "ellipse", "text", "textbox" };

    for( const std::string& k : req.kinds() )
    {
        if( !knownKinds.count( k ) )
            return bad( "kinds: " + k + "? (line, arc, circle, rect, poly, bezier, text, textbox)" );

        kinds.insert( k );
    }

    auto selected = [&]( const BOARD_ITEM* aItem )
    {
        return ( kinds.empty() || kinds.count( drawingKind( aItem ) ) )
               && ( onLayers.empty() || onLayers.count( aItem->GetLayer() ) )
               && ( !area || area->Contains( aItem->GetBoundingBox() ) );
    };

    const bool selecting = area || !onLayers.empty() || !kinds.empty();
    const bool textsOnly = req.add_shapes().empty() && req.edit_shapes().empty() && req.remove_ids().empty()
                           && req.move_by().empty() && !req.remove_selected();

    if( req.add().empty() && req.edit().empty() && req.remove().empty() && textsOnly )
    {
        if( !req.shapes() )
        {
            for( const PCB_TEXT* t : texts )
            {
                if( selected( t ) )
                    describeText( t, out.add_texts() );
            }

            return out;
        }

        for( const BOARD_ITEM* item : drawings )
        {
            if( !selected( item ) )
                continue;

            if( item->Type() == PCB_TEXT_T )
                describeText( static_cast<const PCB_TEXT*>( item ), out.add_texts() );
            else
                describeShape( static_cast<const PCB_SHAPE*>( item ), out.add_shapes() );
        }

        return out;
    }

    // The text an edit / remove names: by id (a unique start of the KIID) or by what it says
    auto find = [&]( const PcbTextSpec& aSpec, std::string& aWhy ) -> PCB_TEXT*
    {
        std::vector<PCB_TEXT*> hits;
        std::string            id = aSpec.id();
        std::transform( id.begin(), id.end(), id.begin(), ::tolower );

        for( PCB_TEXT* t : texts )
        {
            if( !id.empty() ? t->m_Uuid.AsStdString().rfind( id, 0 ) == 0
                            : t->GetText() == wxString::FromUTF8( aSpec.match() ) )
                hits.push_back( t );
        }

        std::string what = !id.empty() ? "id " + aSpec.id() : "\"" + aSpec.match() + "\"";

        if( id.empty() && aSpec.match().empty() )
            aWhy = "(no id or match)";
        else if( hits.empty() )
            aWhy = what + " (no such board text)";
        else if( hits.size() > 1 )
            aWhy = what + " (" + std::to_string( hits.size() ) + " texts: give the id)";

        return hits.size() == 1 ? hits.front() : nullptr;
    };

    // Any board drawing by id
    auto findAny = [&]( const std::string& aId, std::string& aWhy ) -> BOARD_ITEM*
    {
        std::vector<BOARD_ITEM*> hits;
        std::string              id = aId;
        std::transform( id.begin(), id.end(), id.begin(), ::tolower );

        for( BOARD_ITEM* item : drawings )
        {
            if( !id.empty() && item->m_Uuid.AsStdString().rfind( id, 0 ) == 0 )
                hits.push_back( item );
        }

        if( id.empty() )
            aWhy = "(no id)";
        else if( hits.empty() )
            aWhy = "id " + aId + " (no such board shape or text)";
        else if( hits.size() > 1 )
            aWhy = "id " + aId + " (" + std::to_string( hits.size() ) + " items: give more of it)";

        return hits.size() == 1 ? hits.front() : nullptr;
    };

    // Apply a spec's settings to a text (aNew: defaults for what is not given)
    auto apply = [&]( PCB_TEXT* aText, const PcbTextSpec& aSpec, bool aNew, std::string& aErr )
    {
        if( aSpec.has_layer() || aNew )
        {
            wxString     name = aSpec.has_layer() ? wxString::FromUTF8( aSpec.layer() ) : wxString( wxS( "F.SilkS" ) );
            // either name (F.SilkS / F.Silkscreen, F.Fab / F.Fabrication), or "silk" / "fab"
            PCB_LAYER_ID layer = fieldLayer( b, nullptr, name.ToStdString( wxConvUTF8 ) );

            if( layer == UNDEFINED_LAYER || !b->IsLayerEnabled( layer ) )
            {
                aErr = "no layer " + name.ToStdString() + " on this board";
                return;
            }

            const bool wasBack = !aNew && IsBackLayer( aText->GetLayer() );
            aText->SetLayer( layer );

            // as the editor does: text on a back layer reads from below
            if( aNew || wasBack != IsBackLayer( layer ) )
                aText->SetMirrored( IsBackLayer( layer ) );

            if( aNew )
            {
                const BOARD_DESIGN_SETTINGS& bds = b->GetDesignSettings();
                aText->SetTextSize( bds.GetTextSize( layer ) );
                aText->SetTextThickness( bds.GetTextThickness( layer ) );
                aText->SetItalic( bds.GetTextItalic( layer ) );
                aText->SetKeepUpright( bds.GetTextUpright( layer ) );
            }
        }

        if( aSpec.has_text() )
        {
            if( aSpec.text().empty() )
            {
                aErr = "a text is not empty (remove takes one away)";
                return;
            }

            aText->SetText( wxString::FromUTF8( aSpec.text() ) );
        }

        if( aSpec.at_size() == 2 )
            aText->SetPosition( VECTOR2I( nm( aSpec.at( 0 ) ), nm( aSpec.at( 1 ) ) ) );
        else if( aSpec.at_size() )
            aErr = "at is [x, y] mm";

        if( aSpec.by_size() == 2 )
            aText->Move( VECTOR2I( nm( aSpec.by( 0 ) ), nm( aSpec.by( 1 ) ) ) );
        else if( aSpec.by_size() )
            aErr = "by is [dx, dy] mm";

        if( aSpec.has_size() )
        {
            if( aSpec.size() < 0.1 || aSpec.size() > 100 )
            {
                aErr = "size is the text height in mm (0.1 - 100)";
                return;
            }

            aText->SetTextSize( VECTOR2I( nm( aSpec.size() ), nm( aSpec.size() ) ) );

            if( !aSpec.has_thickness() )
                aText->SetTextThickness( nm( aSpec.size() * 0.15 ) );
        }

        if( aSpec.has_thickness() )
        {
            if( aSpec.thickness() <= 0 || aSpec.thickness() > aText->GetTextHeight() / 1e6 )
            {
                aErr = "thickness is mm, more than 0 and at most the size";
                return;
            }

            aText->SetTextThickness( nm( aSpec.thickness() ) );
        }

        if( aSpec.has_angle() )
            aText->SetTextAngle( EDA_ANGLE( aSpec.angle(), DEGREES_T ) );

        if( aSpec.has_justify() )
        {
            if( aSpec.justify() == "left" )
                aText->SetHorizJustify( GR_TEXT_H_ALIGN_LEFT );
            else if( aSpec.justify() == "right" )
                aText->SetHorizJustify( GR_TEXT_H_ALIGN_RIGHT );
            else if( aSpec.justify() == "center" )
                aText->SetHorizJustify( GR_TEXT_H_ALIGN_CENTER );
            else
                aErr = "justify is left, center or right";
        }

        if( aSpec.has_locked() )
            aText->SetLocked( aSpec.locked() );
    };

    // Apply a spec to a shape (aNew: its kind is set, the defaults for what is not given)
    auto applyShape = [&]( PCB_SHAPE* aShape, const PcbShapeSpec& aSpec, bool aNew, std::string& aErr )
    {
        const std::string kind = drawingKind( aShape );
        const bool        box = aShape->Type() == PCB_TEXTBOX_T;

        if( !aNew && !aSpec.kind().empty() && aSpec.kind() != kind )
        {
            aErr = "a " + kind + " stays one (remove it and add a " + aSpec.kind() + ")";
            return;
        }

        if( aSpec.has_layer() || aNew )
        {
            std::string  name = aSpec.has_layer() ? aSpec.layer() : std::string( "F.SilkS" );
            PCB_LAYER_ID layer = fieldLayer( b, nullptr, name );

            if( layer == UNDEFINED_LAYER || !b->IsLayerEnabled( layer ) )
            {
                aErr = "no layer " + name + " on this board";
                return;
            }

            if( IsCopperLayer( layer ) )
            {
                aErr = name + " is copper: tracks (route) and pours (zones) carry nets, a graphic there does not";
                return;
            }

            aShape->SetLayer( layer );

            if( aNew && !aSpec.has_width() )
                aShape->SetWidth( layer == Edge_Cuts ? 100000 : b->GetDesignSettings().GetLineThickness( layer ) );
        }

        if( aSpec.points_size() % 2 )
        {
            aErr = "points are [x, y] pairs";
            return;
        }

        std::vector<VECTOR2I> p;

        for( int i = 0; i + 1 < aSpec.points_size(); i += 2 )
            p.emplace_back( nm( aSpec.points( i ) ), nm( aSpec.points( i + 1 ) ) );

        if( aNew && p.empty() )
        {
            aErr = "give points";
            return;
        }

        if( !p.empty() )
        {
            auto need = [&]( size_t aCount, const char* aWhat )
            {
                if( p.size() != aCount )
                    aErr = "a " + kind + " takes " + aWhat;

                return p.size() == aCount;
            };

            if( box || kind == "rect" )
            {
                if( !need( 2, "two corners [[x0, y0], [x1, y1]]" ) )
                    return;

                VECTOR2I lo( std::min( p[0].x, p[1].x ), std::min( p[0].y, p[1].y ) );
                VECTOR2I hi( std::max( p[0].x, p[1].x ), std::max( p[0].y, p[1].y ) );

                if( hi.x - lo.x < 10000 || hi.y - lo.y < 10000 )
                {
                    aErr = "a rect of at least 0.01 x 0.01 mm";
                    return;
                }

                aShape->SetStart( lo );
                aShape->SetEnd( hi );
            }
            else if( kind == "line" )
            {
                if( !need( 2, "two points" ) )
                    return;

                if( p[0] == p[1] )
                {
                    aErr = "a line's two points are the same";
                    return;
                }

                aShape->SetStart( p[0] );
                aShape->SetEnd( p[1] );
            }
            else if( kind == "arc" )
            {
                if( !need( 3, "three points: start, one on the arc, end" ) )
                    return;

                VECTOR2L a = p[1] - p[0], c = p[2] - p[0];

                // the middle point within 1 um of the line from start to end
                if( std::abs( (double) a.x * c.y - (double) a.y * c.x ) < 1000.0 * (double) std::max<long long>( 1, c.EuclideanNorm() ) )
                {
                    aErr = "an arc's three points are on one line";
                    return;
                }

                aShape->SetArcGeometry( p[0], p[1], p[2] );
            }
            else if( kind == "circle" )
            {
                if( !need( 1, "its centre [[x, y]] and radius" ) )
                    return;

                int r = aSpec.has_radius() ? nm( aSpec.radius() ) : aShape->GetRadius();
                aShape->SetCenter( p[0] );
                aShape->SetEnd( p[0] + VECTOR2I( r, 0 ) );
            }
            else if( kind == "poly" )
            {
                if( p.size() < 3 )
                {
                    aErr = "a poly takes at least 3 points";
                    return;
                }

                aShape->SetPolyPoints( p );
            }
            else
            {
                aErr = "a " + kind + "'s points are not changed here (by moves it)";
                return;
            }
        }

        if( aSpec.has_radius() )
        {
            if( kind != "circle" )
            {
                aErr = "radius is a circle's";
                return;
            }

            if( aSpec.radius() < 0.01 )
            {
                aErr = "a circle's radius is at least 0.01 mm";
                return;
            }

            if( p.empty() )
                aShape->SetEnd( aShape->GetCenter() + VECTOR2I( nm( aSpec.radius() ), 0 ) );
        }
        else if( aNew && kind == "circle" )
        {
            aErr = "a circle takes a radius";
            return;
        }

        if( aSpec.has_corner_radius() )
        {
            if( kind != "rect" || box )
            {
                aErr = "corner_radius is a rect's";
                return;
            }

            BOX2I r( aShape->GetStart(), aShape->GetEnd() - aShape->GetStart() );
            r.Normalize();

            if( aSpec.corner_radius() < 0 || nm( aSpec.corner_radius() ) * 2 > std::min( r.GetWidth(), r.GetHeight() ) )
            {
                aErr = "the corner radius is at most half the shorter side";
                return;
            }

            aShape->SetCornerRadius( nm( aSpec.corner_radius() ) );
        }

        if( aSpec.has_width() )
        {
            if( aSpec.width() < 0 || aSpec.width() > 10 )
            {
                aErr = "width is the line's, 0 - 10 mm";
                return;
            }

            aShape->SetWidth( nm( aSpec.width() ) );
        }

        if( aSpec.has_fill() )
        {
            if( kind != "rect" && kind != "circle" && kind != "poly" )
            {
                aErr = "fill is for a rect, circle or poly";
                return;
            }

            if( aShape->GetLayer() == Edge_Cuts && aSpec.fill() )
            {
                aErr = "an Edge.Cuts shape is a line, not filled";
                return;
            }

            aShape->SetFilled( aSpec.fill() );
        }

        if( aShape->GetWidth() == 0 && !aShape->IsSolidFill() )
        {
            aErr = "width 0 shows nothing unless it is filled";
            return;
        }

        if( aSpec.by_size() == 2 )
            aShape->Move( VECTOR2I( nm( aSpec.by( 0 ) ), nm( aSpec.by( 1 ) ) ) );
        else if( aSpec.by_size() )
            aErr = "by is [dx, dy] mm";

        if( aSpec.has_locked() )
            aShape->SetLocked( aSpec.locked() );
    };

    std::set<BOARD_ITEM*>                                             touched;
    std::vector<std::pair<BOARD_ITEM*, std::unique_ptr<BOARD_ITEM>>>  changes;   // the item, its new state
    std::vector<BOARD_ITEM*>                                          removes;
    std::vector<std::unique_ptr<BOARD_ITEM>>                          made;
    bool                                                              shapesTouched = false;

    auto claim = [&]( BOARD_ITEM* aItem ) -> std::string
    {
        if( touched.insert( aItem ).second )
            return "";

        return "the " + drawingKind( aItem ) + " " + shortId( aItem->m_Uuid ) + " is named twice in one call";
    };

    // a shape's id in edit with only by / layer / locked (kicadd-mcp cannot tell it from a text's)
    std::vector<PcbShapeSpec> shapeEdits( req.edit_shapes().begin(), req.edit_shapes().end() );

    for( const PcbTextSpec& s : req.edit() )
    {
        std::string why;

        if( PCB_TEXT* t = find( s, why ) )
        {
            if( std::string twice = claim( t ); !twice.empty() )
                return bad( twice );

            auto copy = std::unique_ptr<PCB_TEXT>( static_cast<PCB_TEXT*>( t->Clone() ) );
            apply( copy.get(), s, false, why );

            if( !why.empty() )
                return bad( shortId( t->m_Uuid ) + ": " + why );

            changes.emplace_back( t, std::move( copy ) );
            continue;
        }

        std::string why2;
        BOARD_ITEM* item = s.id().empty() ? nullptr : findAny( s.id(), why2 );

        if( item && item->Type() != PCB_TEXT_T )
        {
            if( s.has_text() || s.at_size() || s.has_size() || s.has_thickness() || s.has_angle() || s.has_justify() )
                return bad( "id " + s.id() + " is a " + drawingKind( item ) + ", not a text: points, width, layer, by" );

            PcbShapeSpec& ss = shapeEdits.emplace_back();
            ss.set_id( s.id() );

            if( s.has_layer() )
                ss.set_layer( s.layer() );

            if( s.has_locked() )
                ss.set_locked( s.locked() );

            for( double d : s.by() )
                ss.add_by( d );
        }
        else
        {
            out.add_missing( why );
        }
    }

    for( const PcbTextSpec& s : req.remove() )
    {
        std::string why;

        if( PCB_TEXT* t = find( s, why ) )
        {
            if( std::string twice = claim( t ); !twice.empty() )
                return bad( twice );

            removes.push_back( t );
        }
        else
        {
            out.add_missing( why );
        }
    }

    for( const PcbShapeSpec& s : shapeEdits )
    {
        std::string why;
        BOARD_ITEM* item = findAny( s.id(), why );

        if( !item )
        {
            out.add_missing( why );
            continue;
        }

        if( item->Type() == PCB_TEXT_T )
            return bad( "id " + s.id() + " is a text: change it with edit [{id, text, at, by, ...}]" );

        if( std::string twice = claim( item ); !twice.empty() )
            return bad( twice );

        auto copy = std::unique_ptr<PCB_SHAPE>( static_cast<PCB_SHAPE*>( item->Clone() ) );
        applyShape( copy.get(), s, false, why );

        if( !why.empty() )
            return bad( shortId( item->m_Uuid ) + ": " + why );

        changes.emplace_back( item, std::move( copy ) );
        shapesTouched = true;
    }

    for( const std::string& id : req.remove_ids() )
    {
        std::string why;
        BOARD_ITEM* item = findAny( id, why );

        if( !item )
        {
            out.add_missing( why );
            continue;
        }

        if( std::string twice = claim( item ); !twice.empty() )
            return bad( twice );

        removes.push_back( item );
        shapesTouched |= item->Type() != PCB_TEXT_T;
    }

    // the selection moved or removed
    if( !req.move_by().empty() || req.remove_selected() )
    {
        if( !req.move_by().empty() && req.remove_selected() )
            return bad( "move_by or remove_selected, not both" );

        if( !selecting )
            return bad( "which items: area [x0, y0, x1, y1], layers and / or kinds (everything wholly inside is chosen)" );

        if( !req.move_by().empty() && req.move_by_size() != 2 )
            return bad( "move_by is [dx, dy] mm" );

        int count = 0;

        for( BOARD_ITEM* item : drawings )
        {
            if( !selected( item ) )
                continue;

            if( std::string twice = claim( item ); !twice.empty() )
                return bad( twice + " (in the selection too)" );

            if( req.remove_selected() )
            {
                removes.push_back( item );
            }
            else
            {
                auto copy = std::unique_ptr<BOARD_ITEM>( static_cast<BOARD_ITEM*>( item->Clone() ) );
                copy->Move( VECTOR2I( nm( req.move_by( 0 ) ), nm( req.move_by( 1 ) ) ) );
                changes.emplace_back( item, std::move( copy ) );
            }

            shapesTouched |= item->Type() != PCB_TEXT_T;
            count++;
        }

        if( !count )
            out.add_notes( "nothing is wholly inside the selection" );
        else if( !req.move_by().empty() )
            out.set_moved( count );
    }

    // Everything checked on copies first: a bad value changes nothing
    for( const PcbTextSpec& s : req.add() )
    {
        if( !s.has_text() || s.text().empty() )
            return bad( "add: give the text" );

        if( s.at_size() != 2 )
            return bad( "add: give at [x, y] mm" );

        if( s.by_size() )
            return bad( "add: at places it (by is for edit)" );

        auto        t = std::make_unique<PCB_TEXT>( b );
        std::string err;
        apply( t.get(), s, true, err );

        if( !err.empty() )
            return bad( "add \"" + s.text() + "\": " + err );

        made.push_back( std::move( t ) );
    }

    for( int i = 0; i < req.add_shapes_size(); ++i )
    {
        const PcbShapeSpec& s = req.add_shapes( i );
        static const std::map<std::string, SHAPE_T> shapeOf = { { "line", SHAPE_T::SEGMENT }, { "rect", SHAPE_T::RECTANGLE },
                                                                { "arc", SHAPE_T::ARC }, { "circle", SHAPE_T::CIRCLE },
                                                                { "poly", SHAPE_T::POLY } };
        auto kind = shapeOf.find( s.kind() );

        if( kind == shapeOf.end() )
            return bad( "add_shapes " + std::to_string( i + 1 ) + ": kind is line, arc, circle, rect or poly" );

        if( s.by_size() )
            return bad( "add_shapes " + std::to_string( i + 1 ) + ": points place it (by is for edit)" );

        auto        shape = std::make_unique<PCB_SHAPE>( b, kind->second );
        std::string err;
        applyShape( shape.get(), s, true, err );

        if( !err.empty() )
            return bad( "add_shapes " + std::to_string( i + 1 ) + " (" + s.kind() + "): " + err );

        made.push_back( std::move( shape ) );
        shapesTouched = true;
    }

    if( made.empty() && changes.empty() && removes.empty() )
        return out;

    HISTORY_ENTRY entry;
    int           nChanged = 0;

    for( BOARD_ITEM* item : removes )
    {
        entry.itemsRemoved.push_back( snapshotItem( item ) );
        out.add_removed( shortId( item->m_Uuid ) + " "
                         + ( item->Type() == PCB_TEXT_T ? static_cast<PCB_TEXT*>( item )->GetText().ToStdString()
                                                        : drawingKind( item ) ) );
    }

    for( auto& [item, copy] : changes )
    {
        if( sameItem( *item, *copy ) )
            out.add_notes( shortId( item->m_Uuid ) + ": already so" );
        else
            entry.itemsChanged.emplace_back( snapshotItem( item ), snapshotItem( copy.get() ) ), nChanged++;
    }

    // Edge.Cuts touched: the outline as it will be, and the zones that were the old one
    bool edge = false;

    for( BOARD_ITEM* item : removes )
        edge |= item->GetLayer() == Edge_Cuts;

    for( auto& [item, copy] : changes )
        edge |= ( item->GetLayer() == Edge_Cuts || copy->GetLayer() == Edge_Cuts ) && !sameItem( *item, *copy );

    for( auto& item : made )
        edge |= item->GetLayer() == Edge_Cuts;

    std::vector<ZONE*> follow;
    SHAPE_LINE_CHAIN   newChain;
    std::set<KIID>     offBefore;   // parts over the old outline's edge already

    auto partOff = []( const SHAPE_POLY_SET& aOutline, FOOTPRINT* aFp )
    {
        BOX2I fb = aFp->GetBoundingBox( false );
        return !( aOutline.Contains( fb.GetOrigin() ) && aOutline.Contains( fb.GetEnd() )
                  && aOutline.Contains( VECTOR2I( fb.GetRight(), fb.GetTop() ) )
                  && aOutline.Contains( VECTOR2I( fb.GetLeft(), fb.GetBottom() ) ) );
    };

    if( edge )
    {
        SHAPE_POLY_SET   before, after;
        SHAPE_LINE_CHAIN oldChain;
        const bool       hadOutline = b->GetBoardPolygonOutlines( before, false ) && biggestOutline( before, oldChain );

        if( hadOutline )
        {
            for( FOOTPRINT* fp : b->Footprints() )
            {
                if( partOff( before, fp ) )
                    offBefore.insert( fp->m_Uuid );
            }
        }

        std::set<BOARD_ITEM*>   gone( removes.begin(), removes.end() );
        std::vector<PCB_SHAPE*> future;

        for( BOARD_ITEM* item : b->Drawings() )
        {
            if( item->Type() != PCB_SHAPE_T || gone.count( item ) )
                continue;

            BOARD_ITEM* now = item;

            for( auto& [orig, copy] : changes )
            {
                if( orig == item )
                    now = copy.get();
            }

            if( now->GetLayer() == Edge_Cuts )
                future.push_back( static_cast<PCB_SHAPE*>( now ) );
        }

        for( auto& item : made )
        {
            if( item->Type() == PCB_SHAPE_T && item->GetLayer() == Edge_Cuts )
                future.push_back( static_cast<PCB_SHAPE*>( item.get() ) );
        }

        for( FOOTPRINT* fp : b->Footprints() )
        {
            for( BOARD_ITEM* item : fp->GraphicalItems() )
            {
                if( item->Type() == PCB_SHAPE_T && item->GetLayer() == Edge_Cuts )
                    future.push_back( static_cast<PCB_SHAPE*>( item ) );
            }
        }

        const bool closed = !future.empty()
                            && ConvertOutlineToPolygon( future, after, b->GetDesignSettings().m_MaxError,
                                                        b->GetOutlinesChainingEpsilon(), true, nullptr )
                            && biggestOutline( after, newChain );

        if( hadOutline && closed && !sameOutline( oldChain, newChain ) )
        {
            for( ZONE* zone : b->Zones() )
            {
                const SHAPE_POLY_SET* poly = zone->Outline();
                const bool            was = poly->OutlineCount() == 1 && poly->HoleCount( 0 ) == 0
                                 && sameOutline( poly->COutline( 0 ), oldChain );
                std::string           what = shortId( zone->m_Uuid ) + " "
                                   + ( zone->GetIsRuleArea() ? std::string( "rule area" ) : zone->GetNetname().ToStdString() ) + " on "
                                   + ( zone->GetLayerSet().count() == 1 ? b->GetLayerName( zone->GetLayerSet().Seq().front() ).ToStdString()
                                                                         : std::to_string( zone->GetLayerSet().count() ) + " layers" );

                if( was && ( !req.has_zones_follow() || req.zones_follow() ) )
                    follow.push_back( zone ), out.add_zones( "followed: " + what );
                else if( was )
                    out.add_zones( "left (zones_follow false): " + what );
                else
                    out.add_zones( "left as it is (its own outline): " + what );
            }
        }
    }

    std::vector<KIID> ids;
    MoveResponse      ignored;

    runCommit(
            [&]( BOARD_COMMIT& aCommit )
            {
                for( BOARD_ITEM* item : removes )
                    aCommit.Remove( item );

                for( auto& [item, copy] : changes )
                {
                    if( sameItem( *item, *copy ) )
                        continue;

                    aCommit.Modify( item );
                    // the copy's settings onto the board's own item (a clone: the same KIID)
                    item->SwapItemData( copy.get() );
                    ids.push_back( item->m_Uuid );
                }

                for( std::unique_ptr<BOARD_ITEM>& item : made )
                {
                    entry.itemsAdded.push_back( snapshotItem( item.get() ) );
                    ids.push_back( item->m_Uuid );
                    aCommit.Add( item.release() );
                }

                for( ZONE* zone : follow )
                {
                    HISTORY_ENTRY::ITEM_SNAPSHOT was = snapshotItem( zone );
                    aCommit.Modify( zone );
                    zone->Outline()->RemoveAllContours();
                    zone->Outline()->AddOutline( newChain );
                    zone->UnFill();
                    zone->SetNeedRefill( true );
                    entry.itemsChanged.emplace_back( std::move( was ), snapshotItem( zone ) );
                }

                return std::vector<KIID>();
            },
            wxS( "Agent: board drawings" ), ignored );

    if( !editorOwnsUndo() )
    {
        for( BOARD_ITEM* item : removes )
            delete item;
    }

    for( const KIID& id : ids )
    {
        BOARD_ITEM* item = b->ResolveItem( id, true );

        if( !item )
            continue;

        if( item->Type() == PCB_TEXT_T )
            describeText( static_cast<PCB_TEXT*>( item ), out.add_texts() );
        else if( item->Type() == PCB_SHAPE_T || item->Type() == PCB_TEXTBOX_T )
            describeShape( static_cast<PCB_SHAPE*>( item ), out.add_shapes() );
    }

    // the outline now: closed or not, its size, what is off it
    if( edge )
    {
        SHAPE_POLY_SET outline;
        std::string    why;
        VECTOR2I       where;
        bool           located = false;

        OUTLINE_ERROR_HANDLER onError = [&]( const wxString& aMsg, BOARD_ITEM*, BOARD_ITEM*, const VECTOR2I& aPt )
        {
            if( why.empty() )
                why = aMsg.ToStdString(), where = aPt, located = true;
        };

        if( !b->GetBoardPolygonOutlines( outline, false, &onError ) || outline.OutlineCount() == 0 )
        {
            out.add_edge( "Edge.Cuts is not a closed outline now" + ( why.empty() ? std::string() : ": " + why )
                          + ( located ? " near " + mm4( where.x / 1e6 ) + "," + mm4( where.y / 1e6 ) : std::string() )
                          + " (zones, DRC and export need one: join the ends)" );
        }
        else
        {
            BOX2I box = outline.BBox();
            out.add_edge( "outline " + mm4( box.GetWidth() / 1e6 ) + " x " + mm4( box.GetHeight() / 1e6 ) + " mm, "
                          + mm4( outline.Area() / 1e12 ) + " mm2"
                          + ( outline.OutlineCount() > 1 ? ", " + std::to_string( outline.OutlineCount() ) + " pieces" : "" ) );

            std::string off;
            int         nOff = 0, still = 0;

            for( FOOTPRINT* fp : b->Footprints() )
            {
                if( !partOff( outline, fp ) )
                    continue;

                if( offBefore.count( fp->m_Uuid ) )
                    still++;
                else if( nOff++ < 8 )
                    off += ( off.empty() ? "" : ", " ) + fp->GetReference().ToStdString();
            }

            if( nOff )
                out.add_edge( "parts (partly) outside it now: " + off + ( nOff > 8 ? ", ..." : "" ) + " (or over its edge on purpose: a connector)" );

            if( still )
                out.add_edge( std::to_string( still ) + " part(s) over its edge before too (connectors?)" );

            int tracks = 0;

            for( PCB_TRACK* track : b->Tracks() )
            {
                if( !outline.Contains( track->GetStart() ) || !outline.Contains( track->GetEnd() ) )
                    tracks++;
            }

            if( tracks )
                out.add_edge( std::to_string( tracks ) + " track(s) / via(s) outside it, or across its edge" );
        }
    }

    std::string label;

    if( !made.empty() )
        label += std::to_string( made.size() ) + " added";

    if( nChanged )
        label += ( label.empty() ? "" : ", " ) + std::to_string( nChanged ) + " changed";

    if( !removes.empty() )
        label += ( label.empty() ? "" : ", " ) + std::to_string( removes.size() ) + " removed";

    if( !follow.empty() )
        label += ( label.empty() ? "" : ", " ) + std::to_string( follow.size() ) + " zone(s) to the new outline";

    if( label.empty() )
        return out;

    entry.label = std::string( shapesTouched ? "board drawings: " : "board texts: " ) + label;
    out.set_history_label( entry.label );
    record( std::move( entry ) );
    return out;
}


// ---------------------------------------------------------------------------------------------
// sync_pcb update_footprints="changed" (beta.15 B1)

void KICADD_HANDLER_PCB::updateChangedFootprints( bool aDryRun, SyncFromSchematicResponse& aOut )
{
    BOARD* b = board();
    std::map<LIB_ID, std::shared_ptr<FOOTPRINT>> libs;
    std::vector<std::pair<FOOTPRINT*, FOOTPRINT*>> todo;   // board's, the library's (a copy, to place)
    std::map<std::string, int>                     noLib;  // nickname -> parts: not compared

    for( FOOTPRINT* fp : b->Footprints() )
    {
        const LIB_ID& id = fp->GetFPID();

        if( id.GetLibNickname().empty() || id.GetLibItemName().empty() )
            continue;   // made on the board (mounting holes): no library to compare with

        auto it = libs.find( id );

        if( it == libs.end() )
        {
            std::shared_ptr<FOOTPRINT> lib( loadFromTable( b, id ) );
            std::string                source;

            if( !lib )
                lib = loadFromDirectories( b, id, source );

            it = libs.emplace( id, lib ).first;
        }

        if( !it->second )
        {
            noLib[id.GetLibNickname().wx_str().ToStdString()]++;
            continue;
        }

        WX_STRING_REPORTER why;

        if( !fp->FootprintNeedsUpdate( it->second.get(), BOARD_ITEM::COMPARE_FLAGS::DRC, &why ) )
            continue;

        // the first few differences, in KiCad's words
        std::string what;
        int         n = 0;
        wxStringTokenizer lines( why.GetMessages(), wxS( "\n" ) );

        while( lines.HasMoreTokens() )
        {
            wxString line = lines.GetNextToken().Trim().Trim( false );

            if( line.IsEmpty() || ( line.Contains( wxS( "stackup" ) ) && !line.Contains( wxS( "differs" ) ) ) )
                continue;

            if( n++ < 3 )
                what += ( what.empty() ? "" : "; " ) + line.ToStdString();
        }

        if( n > 3 )
            what += "; ...";

        std::string line = fp->GetReference().ToStdString() + " " + id.Format().wx_str().ToStdString()
                           + ( what.empty() ? "" : ": " + what );

        if( fp->IsLocked() )
        {
            aOut.add_not_updated( line + " (locked: unlock it to update)" );
            continue;
        }

        aOut.add_updated( line );

        if( !aDryRun )
            todo.emplace_back( fp, static_cast<FOOTPRINT*>( it->second->Clone() ) );
    }

    if( !noLib.empty() )
    {
        std::string list;
        int         parts = 0;

        for( const auto& [nick, n] : noLib )
        {
            list += ( list.empty() ? "" : ", " ) + nick + " (" + std::to_string( n ) + ")";
            parts += n;
        }

        aOut.add_not_updated( std::to_string( parts ) + " part(s) not compared: their library is not found: " + list );
    }

    if( todo.empty() )
        return;

    MoveResponse ignored;

    runCommit(
            [&]( BOARD_COMMIT& aCommit )
            {
                for( auto& [old, fresh] : todo )
                {
                    fresh->FixUpPadsForBoard( b );
                    fresh->SetFPID( old->GetFPID() );   // a directory's copy has no nickname
                    fresh->ResetUuid();
                    fresh->RunOnChildren( []( BOARD_ITEM* aChild ) { aChild->ResetUuid(); }, RECURSE_MODE::RECURSE );

                    // like Update Footprints from Library keeping the texts (content, layers,
                    // effects, positions): the library's shape, type, clearances and 3D models;
                    // the board's DNP / BOM / position-file flags (they come from the schematic)
                    const int keep = FP_DNP | FP_EXCLUDE_FROM_BOM | FP_EXCLUDE_FROM_POS_FILES | FP_BOARD_ONLY
                                     | FP_EXCLUDE_FROM_SIM;
                    const int flags = old->GetAttributes() & keep;
                    b->ExchangeFootprint( old, fresh, aCommit, FLIP_DIRECTION::LEFT_RIGHT, true,
                                          false /* delete extra texts */, false /* text layers */,
                                          false /* text effects */, false /* text positions */,
                                          false /* text content */, true /* fabrication attributes */,
                                          true /* clearance overrides */, true /* 3D models */ );
                    fresh->SetAttributes( ( fresh->GetAttributes() & ~keep ) | flags );
                }

                return std::vector<KIID>();
            },
            wxS( "Agent: footprints updated from the library" ), ignored );

    // Headless, the old footprints are ours to delete; the editor's undo owns them otherwise
    if( !editorOwnsUndo() )
    {
        for( auto& [old, fresh] : todo )
            delete old;
    }
}
