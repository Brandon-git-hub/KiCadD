/*
 * KiCadD M5a: schematic generation for agents. See kicadd_handler_sch.h.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include "sch/kicadd_handler_sch.h"
#include "common/kicadd_copilot.h"
#include "common/kicadd_events.h"
#include "common/kicadd_names.h"
#include "common/kicadd_protection.h"
#include "common/kicadd_diskstamp.h"

#include <api/sch_context.h>
#include <base_units.h>
#include <kiface_ids.h>
#include <kiface_services.h>
#include <kiway.h>
#include <ki_exception.h>
#include <lib_id.h>
#include <lib_symbol.h>
#include <libraries/symbol_library_adapter.h>
#include <project.h>
#include <project_sch.h>
#include <pgm_base.h>
#include <libraries/library_manager.h>
#include <sch_commit.h>
#include <sch_edit_frame.h>
#include <tool/tool_manager.h>
#include <sch_field.h>
#include <connection_graph.h>
#include <sch_label.h>
#include <sch_line.h>
#include <sch_shape.h>
#include <sch_textbox.h>
#include <sch_text.h>
#include <geometry/seg.h>
#include <sch_no_connect.h>
#include <sch_pin.h>
#include <sch_reference_list.h>
#include <sch_screen.h>
#include <sch_sheet.h>
#include <sch_sheet_pin.h>
#include <sch_sheet_path.h>
#include <wildcards_and_files_ext.h>
#include <wx/dir.h>
#include <wx/filename.h>
#include <sch_symbol.h>
#include <schematic.h>
#include <netlist_exporters/netlist_exporter_kicad.h>
#include <richio.h>
#include <connectivity/conn_facade.h>
#include <erc/erc.h>
#include <erc/erc_item.h>
#include <erc/erc_settings.h>
#include <junction_helpers.h>
#include <rc_json_schema.h>
#include <sch_io/kicad_sexpr/sch_io_kicad_sexpr.h>
#include <sch_junction.h>
#include <sch_marker.h>
#include <units_provider.h>

#include "common/kicadd_libtable.h"

#include <json_common.h>

#include <algorithm>
#include <cctype>
#include <functional>
#include <map>
#include <set>

using namespace kicadd::schematic;
using kiapi::common::ApiResponseStatus;
using kiapi::common::ApiStatusCode;
using json = nlohmann::json;


struct KICADD_HANDLER_SCH::PIN_AT
{
    SCH_SYMBOL*    symbol = nullptr;
    SCH_PIN*       pin = nullptr;
    SCH_SHEET_PIN* sheetPin = nullptr;   ///< a sheet's pin instead of a symbol's
    SCH_ITEM*      item = nullptr;       ///< what carries the net: pin or sheet pin
    SCH_SHEET_PATH sheet;
    SCH_SCREEN*    screen = nullptr;
    VECTOR2I       pos;
    VECTOR2I       out;      ///< unit step away from the body, in IU
    const char*    side = "";
};


namespace
{

const int GRID = schIUScale.MilsToIU( 50 );     // 1.27 mm connection grid
const int STUB = schIUScale.MilsToIU( 100 );    // 2.54 mm wire stub

ApiResponseStatus makeError( ApiStatusCode aCode, const std::string& aMsg )
{
    ApiResponseStatus e;
    e.set_status( aCode );
    e.set_error_message( aMsg );
    return e;
}

double mm( int aIU )
{
    return schIUScale.IUTomm( aIU );
}

int iu( double aMm )
{
    return schIUScale.mmToIU( aMm );
}

/// "(101.6, 45.72)" in mm
std::string mmPt( const VECTOR2I& aP )
{
    char buf[64];
    std::snprintf( buf, sizeof( buf ), "(%g, %g)", mm( aP.x ), mm( aP.y ) );
    return buf;
}

int snap( int aIU )
{
    return KiROUND( (double) aIU / GRID ) * GRID;
}

std::string str( const wxString& s )
{
    return s.ToStdString( wxConvUTF8 );
}

wxString wx( const std::string& s )
{
    return wxString::FromUTF8( s );
}

std::string pinType( const SCH_PIN* aPin )
{
    std::string t = str( aPin->GetCanonicalElectricalTypeName() );
    std::transform( t.begin(), t.end(), t.begin(), ::tolower );
    return t;
}

/// Labels (any kind) sitting exactly at @a aPos on @a aScreen.
std::vector<SCH_LABEL_BASE*> labelsAt( SCH_SCREEN* aScreen, const VECTOR2I& aPos )
{
    std::vector<SCH_LABEL_BASE*> out;

    for( SCH_ITEM* item : aScreen->Items().Overlapping( aPos ) )
    {
        if( auto* label = dynamic_cast<SCH_LABEL_BASE*>( item ); label && label->GetPosition() == aPos )
            out.push_back( label );
    }

    return out;
}

std::vector<SCH_LINE*> wiresEndingAt( SCH_SCREEN* aScreen, const VECTOR2I& aPos )
{
    std::vector<SCH_LINE*> out;

    for( SCH_ITEM* item : aScreen->Items().Overlapping( SCH_LINE_T, aPos ) )
    {
        auto* line = static_cast<SCH_LINE*>( item );

        if( line->IsWire() && ( line->GetStartPoint() == aPos || line->GetEndPoint() == aPos ) )
            out.push_back( line );
    }

    return out;
}

/// A point where wires stop being one run: a pin, a sheet pin, a junction, a label, a wire
/// passing through, or not exactly one other wire end.
bool isWireNode( SCH_SCREEN* aScreen, const VECTOR2I& aPos, const std::set<SCH_ITEM*>& aRun )
{
    if( aScreen->GetPin( aPos, nullptr, true ) || aScreen->GetSheetPin( aPos ) || aScreen->IsJunction( aPos ) )
        return true;

    int ends = 0;

    for( SCH_ITEM* item : aScreen->Items().Overlapping( SCH_LINE_T, aPos ) )
    {
        auto* line = static_cast<SCH_LINE*>( item );

        if( !line->IsWire() || aRun.count( line ) )
            continue;

        if( line->GetStartPoint() == aPos || line->GetEndPoint() == aPos )
            ends++;
        else if( line->HitTest( aPos, 0 ) )
            return true;   // a T: the point is on another wire's middle
    }

    if( ends != 1 )
        return true;

    for( SCH_ITEM* item : aScreen->Items().Overlapping( aPos ) )
    {
        if( dynamic_cast<SCH_LABEL_BASE*>( item ) && item->GetPosition() == aPos )
            return true;
    }

    return false;
}


/**
 * The run of wire segments aSeed is part of: followed through bends (a point where it meets
 * exactly one other wire end and nothing else) up to the nodes (isWireNode). aEnds gets the
 * run's two end points.
 */
std::set<SCH_ITEM*> wireRun( SCH_SCREEN* aScreen, SCH_LINE* aSeed, std::vector<VECTOR2I>* aEnds = nullptr )
{
    std::set<SCH_ITEM*>   run{ aSeed };
    std::vector<VECTOR2I> todo{ aSeed->GetStartPoint(), aSeed->GetEndPoint() };

    while( !todo.empty() )
    {
        VECTOR2I p = todo.back();
        todo.pop_back();

        if( isWireNode( aScreen, p, run ) )
        {
            if( aEnds )
                aEnds->push_back( p );

            continue;
        }

        for( SCH_LINE* next : wiresEndingAt( aScreen, p ) )
        {
            if( run.insert( next ).second )
                todo.push_back( next->GetStartPoint() == p ? next->GetEndPoint() : next->GetStartPoint() );
        }
    }

    return run;
}


SCH_NO_CONNECT* noConnectAt( SCH_SCREEN* aScreen, const VECTOR2I& aPos )
{
    for( SCH_ITEM* item : aScreen->Items().Overlapping( SCH_NO_CONNECT_T, aPos ) )
    {
        if( item->GetPosition() == aPos )
            return static_cast<SCH_NO_CONNECT*>( item );
    }

    return nullptr;
}

/// Something at @a aPos a new wire end or label would connect to.
bool occupied( SCH_SCREEN* aScreen, const VECTOR2I& aPos )
{
    if( !labelsAt( aScreen, aPos ).empty() || !wiresEndingAt( aScreen, aPos ).empty() || noConnectAt( aScreen, aPos ) )
        return true;

    // the middle of a wire: an end put there connects to it as well
    for( SCH_ITEM* item : aScreen->Items().Overlapping( SCH_LINE_T, aPos ) )
    {
        auto* line = static_cast<SCH_LINE*>( item );

        if( ( line->IsWire() || line->IsBus() ) && line->HitTest( aPos, 0 ) )
            return true;
    }

    for( SCH_ITEM* item : aScreen->Items().Overlapping( SCH_SYMBOL_T, aPos ) )
    {
        for( SCH_PIN* pin : static_cast<SCH_SYMBOL*>( item )->GetPins( nullptr ) )
        {
            if( pin->GetPosition() == aPos )
                return true;
        }
    }

    return false;
}

/// Unit step from a symbol pin's connection point away from the body (where a wire leaves).
VECTOR2I pinOut( const SCH_PIN* aPin, const SCH_SYMBOL* aSymbol )
{
    switch( aPin->PinDrawOrient( aSymbol->GetTransform() ) )
    {
    case PIN_ORIENTATION::PIN_RIGHT: return { -1, 0 };
    case PIN_ORIENTATION::PIN_LEFT:  return { 1, 0 };
    case PIN_ORIENTATION::PIN_UP:    return { 0, 1 };
    default:                         return { 0, -1 };
    }
}

/// Label text runs away from the pin it sits next to.
void spinAway( SCH_LABEL_BASE* aLabel, const VECTOR2I& aOut )
{
    if( aOut.x < 0 )
        aLabel->SetSpinStyle( SPIN_STYLE::LEFT );
    else if( aOut.x > 0 )
        aLabel->SetSpinStyle( SPIN_STYLE::RIGHT );
    else if( aOut.y < 0 )
        aLabel->SetSpinStyle( SPIN_STYLE::UP );
    else
        aLabel->SetSpinStyle( SPIN_STYLE::BOTTOM );
}

/// Power symbols on a screen with their pin at @a aPos.
std::vector<SCH_SYMBOL*> powerSymbolsAt( SCH_SCREEN* aScreen, const VECTOR2I& aPos )
{
    std::vector<SCH_SYMBOL*> out;

    for( SCH_ITEM* item : aScreen->Items().Overlapping( SCH_SYMBOL_T, aPos ) )
    {
        auto* symbol = static_cast<SCH_SYMBOL*>( item );

        if( !symbol->IsPower() )
            continue;

        for( SCH_PIN* pin : symbol->GetPins( nullptr ) )
        {
            if( pin->GetPosition() == aPos )
            {
                out.push_back( symbol );
                break;
            }
        }
    }

    return out;
}

bool groundName( const std::string& aNet )
{
    std::string n = aNet;
    std::transform( n.begin(), n.end(), n.begin(), ::toupper );
    return n.find( "GND" ) != std::string::npos || n.find( "VSS" ) != std::string::npos || n == "0V"
           || n.rfind( "EARTH", 0 ) == 0;
}

std::string sexprQuote( const std::string& aText )
{
    std::string s = "\"";

    for( char c : aText )
    {
        if( c == '"' || c == '\\' )
            s += '\\';

        s += c;
    }

    return s + "\"";
}

/// "input" -> the label shape; false when unknown.
bool shapeOf( const std::string& aName, LABEL_FLAG_SHAPE& aOut )
{
    static const std::map<std::string, LABEL_FLAG_SHAPE> shapes = {
        { "input", LABEL_FLAG_SHAPE::L_INPUT },         { "output", LABEL_FLAG_SHAPE::L_OUTPUT },
        { "bidirectional", LABEL_FLAG_SHAPE::L_BIDI },  { "bidi", LABEL_FLAG_SHAPE::L_BIDI },
        { "tri_state", LABEL_FLAG_SHAPE::L_TRISTATE },  { "passive", LABEL_FLAG_SHAPE::L_UNSPECIFIED } };

    auto it = shapes.find( aName );

    if( it == shapes.end() )
        return false;

    aOut = it->second;
    return true;
}


/// The screens of @a aHierarchy, each once (a sheet file used twice is one screen).
std::vector<SCH_SCREEN*> screensOf( const SCH_SHEET_LIST& aHierarchy )
{
    std::vector<SCH_SCREEN*> out;

    for( const SCH_SHEET_PATH& path : aHierarchy )
        if( SCH_SCREEN* s = path.LastScreen(); s && std::find( out.begin(), out.end(), s ) == out.end() )
            out.push_back( s );

    return out;
}


/// The sheet paths showing @a aScreen: the instances of its file, in hierarchy order (one for a
/// file used once).
std::vector<SCH_SHEET_PATH> instancesOf( const SCH_SHEET_LIST& aHierarchy, const SCH_SCREEN* aScreen )
{
    std::vector<SCH_SHEET_PATH> out;

    for( const SCH_SHEET_PATH& path : aHierarchy )
        if( path.LastScreen() == aScreen )
            out.push_back( path );

    return out;
}


/// "in channel_strip.kicad_sch: all 4 instances" for an edit on a file used more than once, else "".
std::string sharedNote( const SCH_SHEET_LIST& aHierarchy, const SCH_SCREEN* aScreen )
{
    const size_t n = aScreen ? instancesOf( aHierarchy, aScreen ).size() : 0;

    if( n < 2 )
        return {};

    return "in " + str( wxFileName( aScreen->GetFileName() ).GetFullName() ) + ": all " + std::to_string( n )
           + " instances";
}


/// The schematic's own copy of @a aId (what the .kicad_sch keeps of every symbol it uses): the
/// one most of its symbols with that lib_id use, its cache name in @a aName ("Device:R", or
/// "Device:R_1" when KiCad kept a changed copy apart), how many copies differ in @a aVariants.
/// Null when no symbol uses @a aId.
const LIB_SYMBOL* embeddedCopy( const SCH_SHEET_LIST& aHierarchy, const LIB_ID& aId, wxString& aName, int& aVariants )
{
    std::map<wxString, std::pair<int, const LIB_SYMBOL*>> seen;

    for( SCH_SCREEN* screen : screensOf( aHierarchy ) )
    {
        for( SCH_ITEM* item : screen->Items().OfType( SCH_SYMBOL_T ) )
        {
            const SCH_SYMBOL* sym = static_cast<const SCH_SYMBOL*>( item );

            if( sym->GetLibId() == aId && sym->GetLibSymbolRef() )
            {
                auto& [n, copy] = seen[sym->GetSchSymbolLibraryName()];
                n++;
                copy = sym->GetLibSymbolRef().get();
            }
        }
    }

    const LIB_SYMBOL* best = nullptr;
    int               most = 0;

    for( const auto& [name, use] : seen )
    {
        if( use.first > most )
        {
            most = use.first;
            best = use.second;
            aName = name;
        }
    }

    aVariants = (int) seen.size();
    return best;
}


/// Why @a aId is not there and what to use instead, for an agent: is its library in the tables
/// (KiCadD ships none but power), the symbols this schematic already uses for the same thing
/// (same name, or the reference letters @a aRef has; the most used first), the other ways.
std::string notFoundHint( SYMBOL_LIBRARY_ADAPTER* aAdapter, const SCH_SHEET_LIST& aHierarchy, const LIB_ID& aId,
                          const std::string& aRef )
{
    const wxString lib = aId.GetLibNickname();
    const wxString item = aId.GetLibItemName();
    std::string    out;

    if( !aAdapter->HasLibrary( lib ) )
    {
        std::vector<std::string> names;

        if( std::optional<LIBRARY_TABLE*> prj = aAdapter->ProjectTable(); prj && *prj )
            for( const LIBRARY_TABLE_ROW& row : ( *prj )->Rows() )
                names.push_back( str( row.Nickname() ) );

        out = ": no library " + str( lib ) + " in the project's sym-lib-table (KiCadD ships no symbol libraries, "
              "power:* is generated)";

        if( !names.empty() )
        {
            out += "; it has ";

            for( size_t i = 0; i < names.size() && i < 8; ++i )
                out += ( i ? ", " : "" ) + names[i];

            if( names.size() > 8 )
                out += " and " + std::to_string( names.size() - 8 ) + " more";
        }
    }
    else
    {
        out = ": library " + str( lib ) + " has no symbol " + str( item );
    }

    // the reference letters: of the ref asked ("R?", "R5" -> "R"), else of the symbol's name
    // when it reads like one ("R", "C", "LED" -> none)
    auto letters = []( const wxString& s )
    {
        wxString l;

        for( wxUniChar c : s )
        {
            if( !wxIsalpha( c ) )
                break;

            l += c;
        }

        return l.Upper();
    };

    wxString prefix = letters( wx( aRef ) );

    if( prefix.IsEmpty() && item.length() <= 2 )
        prefix = letters( item );

    std::map<wxString, int> uses;

    for( const SCH_SHEET_PATH& path : aHierarchy )
    {
        for( SCH_ITEM* it : path.LastScreen()->Items().OfType( SCH_SYMBOL_T ) )
        {
            const SCH_SYMBOL* sym = static_cast<const SCH_SYMBOL*>( it );

            if( sym->IsPower() )
                continue;

            if( sym->GetLibId().GetLibItemName().wx_str().IsSameAs( item, false )
                || ( !prefix.IsEmpty() && letters( sym->GetRef( &path ) ) == prefix ) )
            {
                uses[sym->GetLibId().Format().wx_str()]++;
            }
        }
    }

    std::vector<std::pair<int, wxString>> ranked;

    for( const auto& [id, n] : uses )
        ranked.emplace_back( n, id );

    std::sort( ranked.begin(), ranked.end(), []( const auto& a, const auto& b ) { return a.first > b.first; } );

    if( !ranked.empty() )
    {
        out += "; this schematic uses ";

        for( size_t i = 0; i < ranked.size() && i < 3; ++i )
            out += ( i ? ", " : "" ) + str( ranked[i].second ) + " (" + std::to_string( ranked[i].first ) + ")";

        out += std::string( " for " ) + ( prefix.IsEmpty() ? str( item ) : str( prefix ) + "*" ) + " parts";
    }

    return out + "; or lcsc (an LCSC part), lib_create_symbol (a symbol of your own)";
}


/// Labels a power symbol overrules: on wire connected to a power pin whose name differs, the net
/// takes the power pin's name (it outranks a label) and joins every other net with that power
/// pin; KiCad's ERC says nothing (no two drivers of one rank). E.g. a power input pin named
/// PWR_FLAG on VIN, +5V and GND makes them one net. Needs the connectivity up to date.
std::vector<std::string> overruledLabels( SCHEMATIC* aSch )
{
    std::vector<std::string>                out;
    std::set<std::pair<wxString, wxString>> seen;
    const SCH_CONNECTIVITY::FACADE&         conn = aSch->Connectivity();

    for( const SCH_SHEET_PATH& path : aSch->Hierarchy() )
    {
        for( SCH_ITEM* it : path.LastScreen()->Items().OfType( SCH_SYMBOL_T ) )
        {
            SCH_SYMBOL* sym = static_cast<SCH_SYMBOL*>( it );

            if( !sym->IsPower() )
                continue;

            for( SCH_PIN* pin : sym->GetPins( &path ) )
            {
                if( !pin->IsPower() )
                    continue;

                std::optional<SCH_CONNECTIVITY::ITEM_VIEW> view = conn.Connection( pin->m_Uuid, path.Path() );

                if( !view || !view->IsNet() )
                    continue;

                const wxString net = view->Name( true );

                // what is wired to the pin (wires and junctions walked; labels join by name, so
                // the walk stops at them)
                std::set<SCH_ITEM*>    done{ pin };
                std::vector<SCH_ITEM*> todo = view->ConnectedItems();

                while( !todo.empty() )
                {
                    SCH_ITEM* item = todo.back();
                    todo.pop_back();

                    if( !item || !done.insert( item ).second )
                        continue;

                    if( item->Type() == SCH_LABEL_T || item->Type() == SCH_GLOBAL_LABEL_T )
                    {
                        const wxString label = static_cast<SCH_LABEL_BASE*>( item )->GetText();

                        if( label != net && seen.insert( { label, net } ).second )
                            out.push_back( "label " + str( label ) + " (" + str( path.PathHumanReadable() )
                                           + ") is wired to the power pin of " + str( sym->GetRef( &path ) )
                                           + ": the net is " + str( net ) + ", one with every other " + str( net )
                                           + " (a label does not rename a power net)" );

                        continue;
                    }

                    if( item->Type() != SCH_LINE_T && item->Type() != SCH_JUNCTION_T )
                        continue;

                    if( std::optional<SCH_CONNECTIVITY::ITEM_VIEW> v = conn.Connection( item->m_Uuid, path.Path() ) )
                        for( SCH_ITEM* next : v->ConnectedItems() )
                            todo.push_back( next );
                }
            }
        }
    }

    return out;
}

} // namespace


std::string KICADD_HANDLER_SCH::shapeName( LABEL_FLAG_SHAPE aShape )
{
    switch( aShape )
    {
    case LABEL_FLAG_SHAPE::L_INPUT:    return "input";
    case LABEL_FLAG_SHAPE::L_OUTPUT:   return "output";
    case LABEL_FLAG_SHAPE::L_BIDI:     return "bidirectional";
    case LABEL_FLAG_SHAPE::L_TRISTATE: return "tri_state";
    default:                           return "passive";
    }
}


KICADD_HANDLER_SCH::KICADD_HANDLER_SCH( std::shared_ptr<SCH_CONTEXT> aContext ) :
        API_HANDLER(),
        m_context( std::move( aContext ) )
{
    // the project was just read with the schematic: what an edit from outside is told by
    if( m_context )
        kicadd::diskstamp::Note( m_context->Prj().GetProjectFullName() );

    registerHandler<GetSchSummary, SchSummary>( &KICADD_HANDLER_SCH::handleGetSummary );
    registerHandler<SchAddPart, SchPartResponse>( &KICADD_HANDLER_SCH::handleAddPart );
    registerHandler<SchGetPart, SchPartResponse>( &KICADD_HANDLER_SCH::handleGetPart );
    registerHandler<SchConnect, SchConnectResponse>( &KICADD_HANDLER_SCH::handleConnect );
    registerHandler<SchDisconnect, SchConnectResponse>( &KICADD_HANDLER_SCH::handleDisconnect );
    registerHandler<GetSchNetlist, SchNetlist>( &KICADD_HANDLER_SCH::handleGetNetlist );
    registerHandler<SchDeleteParts, SchConnectResponse>( &KICADD_HANDLER_SCH::handleDeleteParts );
    registerHandler<SchSave, SchConnectResponse>( &KICADD_HANDLER_SCH::handleSave );
    registerHandler<GetSchNetlistText, SchNetlistText>( &KICADD_HANDLER_SCH::handleNetlistText );
    registerHandler<SchAddSheet, SchSheetResponse>( &KICADD_HANDLER_SCH::handleAddSheet );
    registerHandler<SchMove, SchPartResponse>( &KICADD_HANDLER_SCH::handleMove );
    registerHandler<SchWire, SchWireResponse>( &KICADD_HANDLER_SCH::handleWire );
    registerHandler<SchText, SchTextResponse>( &KICADD_HANDLER_SCH::handleText );
    registerHandler<SchRunErc, SchErcResponse>( &KICADD_HANDLER_SCH::handleRunErc );
    registerHandler<SchAudit, SchAuditResponse>( &KICADD_HANDLER_SCH::handleAudit );
    registerHandler<SchCreateSymbol, SchCreateSymbolResponse>( &KICADD_HANDLER_SCH::handleCreateSymbol );
    registerHandler<SchUndo, SchHistoryResponse>( &KICADD_HANDLER_SCH::handleUndo );
    registerHandler<SchSetFields, SchConnectResponse>( &KICADD_HANDLER_SCH::handleSetFields );
    registerHandler<RegisterLibrary, RegisterLibraryResponse>( &KICADD_HANDLER_SCH::handleRegisterLibrary );
    registerHandler<SchRender, SchRenderResponse>( &KICADD_HANDLER_SCH::handleRender );
    registerHandler<SchSheetSvg, SchSvgResponse>( &KICADD_HANDLER_SCH::handleSheetSvg );
    registerHandler<SchExportPdf, SchExportPdfResponse>( &KICADD_HANDLER_SCH::handleExportPdf );
    registerHandler<SchSimRegion, SchSimRegionResponse>( &KICADD_HANDLER_SCH::handleSimRegion );
    registerHandler<SchAnnotate, SchAnnotateResponse>( &KICADD_HANDLER_SCH::handleAnnotate );
    registerHandler<SchTitleBlock, SchTitleBlockResponse>( &KICADD_HANDLER_SCH::handleTitleBlock );
}


KICADD_HANDLER_SCH::~KICADD_HANDLER_SCH() = default;


SCHEMATIC* KICADD_HANDLER_SCH::schematic() const
{
    return m_context ? m_context->GetSchematic() : nullptr;
}


void KICADD_HANDLER_SCH::rebuildConnectivity()
{
    if( SCHEMATIC* sch = schematic() )
        sch->RebuildConnectivity();
}


SCH_EDIT_FRAME* KICADD_HANDLER_SCH::editor() const
{
    TOOL_MANAGER* mgr = m_context ? m_context->GetToolManager() : nullptr;
    return mgr ? dynamic_cast<SCH_EDIT_FRAME*>( mgr->GetToolHolder() ) : nullptr;
}


std::optional<ApiResponseStatus> KICADD_HANDLER_SCH::busy() const
{
    // the user's switch in the Co-pilot panel (phase 4 item 1)
    if( kicadd::COPILOT::Get().Paused() )
        return makeError( ApiStatusCode::AS_BUSY, kicadd::COPILOT::PausedMessage() );

    if( !m_context || m_context->CanAcceptApiCommands() )
        return std::nullopt;

    return makeError( ApiStatusCode::AS_BUSY,
                      "the Schematic Editor is busy: the user is in an interactive tool (drawing a "
                      "wire, moving, a dialog); the edit was not applied" );
}


void KICADD_HANDLER_SCH::announce( const wxString& aWhat ) const
{
    // the web view's Schematic tab reloads its sheet
    kicadd::EVENTS::Get().Publish( "sch" );

    // the Co-pilot log is shared with the PCB Editor: say which editor
    wxString what = aWhat;
    what.StartsWith( wxS( "Agent: " ), &what );
    kicadd::COPILOT::Get().Edit( wxS( "schematic: " ) + what );

    // The commit has updated the view; an API request (unlike a tool event) does not repaint
    // the canvas by itself.
    if( SCH_EDIT_FRAME* frame = editor() )
    {
        frame->SetStatusText( aWhat );
        frame->GetCanvas()->Refresh();
    }
}


std::vector<std::pair<SCH_SYMBOL*, SCH_SHEET_PATH>> KICADD_HANDLER_SCH::findSymbols( const std::string& aRef )
{
    std::vector<std::pair<SCH_SYMBOL*, SCH_SHEET_PATH>> out;
    wxString                                            ref = wx( aRef );

    for( const SCH_SHEET_PATH& sheet : schematic()->Hierarchy() )
    {
        for( SCH_ITEM* item : sheet.LastScreen()->Items().OfType( SCH_SYMBOL_T ) )
        {
            auto* symbol = static_cast<SCH_SYMBOL*>( item );

            if( symbol->GetRef( &sheet ).CmpNoCase( ref ) == 0 )
                out.emplace_back( symbol, sheet );
        }
    }

    return out;
}


std::vector<std::pair<SCH_SHEET*, SCH_SHEET_PATH>> KICADD_HANDLER_SCH::findSheetSymbols( const std::string& aName )
{
    std::vector<std::pair<SCH_SHEET*, SCH_SHEET_PATH>> out;

    for( const SCH_SHEET_PATH& sheet : schematic()->Hierarchy() )
    {
        for( SCH_ITEM* item : sheet.LastScreen()->Items().OfType( SCH_SHEET_T ) )
        {
            auto*          child = static_cast<SCH_SHEET*>( item );
            SCH_SHEET_PATH path = sheet;
            path.push_back( child );

            if( str( child->GetName() ) == aName || str( path.PathHumanReadable() ) == aName
                || str( path.PathHumanReadable( true, true ) ) == aName )
                out.emplace_back( child, sheet );
        }
    }

    return out;
}


std::optional<SCH_SHEET_PATH> KICADD_HANDLER_SCH::findSheet( const std::string& aNameOrPath, std::string& aError )
{
    SCH_SHEET_LIST hierarchy = schematic()->Hierarchy();

    if( aNameOrPath.empty() || aNameOrPath == "/"
        || wx( aNameOrPath ) == wxFileName( schematic()->RootScreen()->GetFileName() ).GetFullName() )
        return hierarchy.empty() ? std::nullopt : std::optional<SCH_SHEET_PATH>( hierarchy[0] );

    std::vector<SCH_SHEET_PATH> found;

    for( const SCH_SHEET_PATH& path : hierarchy )
    {
        if( path.size() < 2 )
            continue;

        if( str( path.Last()->GetName() ) == aNameOrPath || str( path.PathHumanReadable() ) == aNameOrPath
            || str( path.PathHumanReadable( true, true ) ) == aNameOrPath )
            found.push_back( path );
    }

    // a sheet's file: its only instance, or the instances to choose from
    if( found.empty() && aNameOrPath.find( ".kicad_sch" ) != std::string::npos )
    {
        std::string list;

        for( const SCH_SHEET_PATH& path : hierarchy )
        {
            if( path.size() >= 2 && wxFileName( path.LastScreen()->GetFileName() ).GetFullName() == wx( aNameOrPath ) )
            {
                found.push_back( path );
                list += ( list.empty() ? "" : ", " ) + str( path.PathHumanReadable() );
            }
        }

        if( found.size() > 1 )
        {
            aError = aNameOrPath + " has " + std::to_string( found.size() ) + " instances: give one, " + list;
            return std::nullopt;
        }
    }

    if( found.size() == 1 )
        return found[0];

    aError = found.empty() ? "no sheet " + aNameOrPath
                           : "sheet " + aNameOrPath + " is used more than once; give its path (\"/Parent/"
                                     + aNameOrPath + "/\")";
    return std::nullopt;
}


void KICADD_HANDLER_SCH::packSheet( SCH_SHEET* aSheet, const SCH_SHEET_PATH& aParent, SchSheet& aOut )
{
    SCH_SHEET_PATH path = aParent;
    path.push_back( aSheet );

    wxFileName file( aSheet->GetFileName() );

    aOut.set_name( str( aSheet->GetName() ) );
    aOut.set_file( str( file.GetFullPath() ) );
    aOut.set_path( str( path.PathHumanReadable() ) );
    aOut.set_parent( str( aParent.PathHumanReadable() ) );
    aOut.set_x( mm( aSheet->GetPosition().x ) );
    aOut.set_y( mm( aSheet->GetPosition().y ) );
    aOut.set_width( mm( aSheet->GetSize().x ) );
    aOut.set_height( mm( aSheet->GetSize().y ) );

    int parts = 0;

    if( SCH_SCREEN* screen = aSheet->GetScreen() )
    {
        for( SCH_ITEM* item : screen->Items().OfType( SCH_SYMBOL_T ) )
        {
            if( !static_cast<SCH_SYMBOL*>( item )->IsPower() )
                parts++;
        }
    }

    aOut.set_parts( parts );

    for( SCH_SHEET_PIN* sp : aSheet->GetPins() )
    {
        SchSheetPin* p = aOut.add_pins();
        p->set_name( str( sp->GetText() ) );
        p->set_direction( shapeName( sp->GetShape() ) );
        p->set_side( sp->GetSide() == SHEET_SIDE::LEFT    ? "left"
                     : sp->GetSide() == SHEET_SIDE::RIGHT ? "right"
                     : sp->GetSide() == SHEET_SIDE::TOP   ? "up"
                                                          : "down" );
        // its net on the parent: only when something is attached there (otherwise connectivity
        // reports the net inside the sheet)
        if( !wiresEndingAt( aParent.LastScreen(), sp->GetPosition() ).empty()
            || !labelsAt( aParent.LastScreen(), sp->GetPosition() ).empty() )
            p->set_net( pinNet( sp, aParent ) );
        p->set_x( mm( sp->GetPosition().x ) );
        p->set_y( mm( sp->GetPosition().y ) );
    }
}


void KICADD_HANDLER_SCH::hierarchyChanged()
{
    schematic()->RefreshHierarchy();

    if( SCH_EDIT_FRAME* frame = editor() )
        frame->UpdateHierarchyNavigator();
}


bool KICADD_HANDLER_SCH::findPin( const std::string& aRef, const std::string& aPin, PIN_AT& aOut,
                                  std::string& aError )
{
    auto symbols = findSymbols( aRef );

    // no such part: a sheet of that name, and its pin
    if( symbols.empty() )
    {
        std::vector<std::pair<SCH_SHEET*, SCH_SHEET_PATH>> sheets = findSheetSymbols( aRef );

        if( sheets.empty() )
        {
            aError = "no part or sheet " + aRef;
            return false;
        }

        if( sheets.size() > 1 )
        {
            aError = "sheet name " + aRef + " is used more than once; give its path";
            return false;
        }

        auto& [sheet, parent] = sheets[0];

        for( SCH_SHEET_PIN* sp : sheet->GetPins() )
        {
            if( str( sp->GetText() ) != aPin )
                continue;

            aOut = PIN_AT();
            aOut.sheetPin = sp;
            aOut.item = sp;
            aOut.sheet = parent;
            aOut.screen = parent.LastScreen();
            aOut.pos = sp->GetPosition();

            switch( sp->GetSide() )
            {
            case SHEET_SIDE::LEFT:   aOut.out = { -1, 0 }; aOut.side = "left";  break;
            case SHEET_SIDE::RIGHT:  aOut.out = { 1, 0 };  aOut.side = "right"; break;
            case SHEET_SIDE::TOP:    aOut.out = { 0, -1 }; aOut.side = "up";    break;
            default:                 aOut.out = { 0, 1 };  aOut.side = "down";  break;
            }

            return true;
        }

        aError = "sheet " + aRef + " has no pin " + aPin + " (a port of the sheet: sch_connect ports)";
        return false;
    }

    std::vector<PIN_AT> byNumber, byName;

    for( auto& [symbol, sheet] : symbols )
    {
        for( SCH_PIN* pin : symbol->GetPins( &sheet ) )
        {
            PIN_AT at;
            at.symbol = symbol;
            at.pin = pin;
            at.item = pin;
            at.sheet = sheet;
            at.screen = sheet.LastScreen();
            at.pos = pin->GetPosition();

            // The pin's orientation is the direction from its connection point to the body;
            // a wire leaves the other way.
            switch( pin->PinDrawOrient( symbol->GetTransform() ) )
            {
            case PIN_ORIENTATION::PIN_RIGHT: at.out = { -1, 0 }; at.side = "left";  break;
            case PIN_ORIENTATION::PIN_LEFT:  at.out = { 1, 0 };  at.side = "right"; break;
            case PIN_ORIENTATION::PIN_UP:    at.out = { 0, 1 };  at.side = "down";  break;
            default:                         at.out = { 0, -1 }; at.side = "up";    break;
            }

            if( str( pin->GetNumber() ) == aPin )
                byNumber.push_back( at );
            else if( str( pin->GetShownName() ) == aPin || str( pin->GetName() ) == aPin )
                byName.push_back( at );
        }
    }

    if( byNumber.size() == 1 || ( byNumber.empty() && byName.size() == 1 ) )
    {
        aOut = byNumber.empty() ? byName[0] : byNumber[0];
        return true;
    }

    if( byNumber.size() > 1 || byName.size() > 1 )
        aError = aRef + " pin " + aPin + " is ambiguous (" + std::to_string( std::max( byNumber.size(), byName.size() ) )
                 + " pins); use the pin number";
    else
        aError = aRef + " has no pin " + aPin + ( symbols.size() == 1 && symbols[0].first->IsMultiUnit()
                                                          ? " on the units placed so far"
                                                          : "" );

    return false;
}


std::string KICADD_HANDLER_SCH::pinNet( SCH_ITEM* aPin, const SCH_SHEET_PATH& aSheet )
{
    std::optional<SCH_CONNECTIVITY::ITEM_VIEW> view =
            schematic()->Connectivity().Connection( aPin->m_Uuid, aSheet.Path() );

    if( !view || !view->IsNet() || view->IsUnconnected() )
        return {};

    // a pin on its own still gets a net, named "unconnected-(U1-VOUT-Pad2)"
    std::string name = str( view->Name() );
    return name.rfind( "unconnected-", 0 ) == 0 ? std::string() : name;
}


std::map<std::string, std::string> KICADD_HANDLER_SCH::pinNets( std::map<std::string, std::string>* aTwin )
{
    std::map<std::string, std::string> out;
    const SCH_SHEET_LIST                hierarchy = schematic()->Hierarchy();

    for( const SCH_SHEET_PATH& sheet : hierarchy )
    {
        const bool shared = aTwin && instancesOf( hierarchy, sheet.LastScreen() ).size() > 1;

        for( SCH_ITEM* item : sheet.LastScreen()->Items().OfType( SCH_SYMBOL_T ) )
        {
            auto* symbol = static_cast<SCH_SYMBOL*>( item );

            if( symbol->IsPower() )
                continue;

            std::string ref = str( symbol->GetRef( &sheet ) );

            // not annotated yet ("R?"): told apart by sheet and place
            if( ref.empty() || ref.back() == '?' )
                ref += "@" + str( sheet.PathHumanReadable() ) + std::to_string( symbol->GetPosition().x ) + ","
                       + std::to_string( symbol->GetPosition().y );

            for( SCH_PIN* pin : symbol->GetPins( &sheet ) )
            {
                const std::string key = ref + "." + str( pin->GetNumber() );
                out[key] = pinNet( pin, sheet );

                // the same pin in the other instances of a shared sheet file has the same twin id
                if( shared )
                    ( *aTwin )[key] = str( symbol->m_Uuid.AsString() ) + "." + str( pin->GetNumber() );
            }
        }
    }

    return out;
}


std::vector<std::string> KICADD_HANDLER_SCH::netChanges( const std::map<std::string, std::string>& aBefore,
                                                         const std::map<std::string, std::string>& aAfter, bool aNew,
                                                         const std::map<std::string, std::string>* aTwin )
{
    std::vector<std::string> out;
    std::map<std::string, std::pair<size_t, int>> twinAt;   // twin id -> (its line, other instances)

    // a change in a shared sheet file is the same in every instance: one line, the count said
    auto twinSeen = [&]( const std::string& aKey )
    {
        auto t = aTwin ? aTwin->find( aKey ) : std::map<std::string, std::string>::const_iterator();

        if( !aTwin || t == aTwin->end() )
            return false;

        auto [it, fresh] = twinAt.emplace( t->second, std::make_pair( out.size(), 0 ) );

        if( !fresh )
            it->second.second++;

        return !fresh;
    };

    auto shown = []( const std::string& aKey )
    {
        const size_t at = aKey.find( '@' );
        const size_t dot = aKey.rfind( '.' );
        return at == std::string::npos ? aKey : aKey.substr( 0, at ) + aKey.substr( dot );
    };

    auto net = []( const std::string& aNet ) { return aNet.empty() ? std::string( "(none)" ) : aNet; };

    for( const auto& [key, now] : aAfter )
    {
        auto was = aBefore.find( key );

        if( was == aBefore.end() )
        {
            if( aNew && !now.empty() && !twinSeen( key ) )
                out.push_back( shown( key ) + ": (new) -> " + now );
        }
        else if( was->second != now && !twinSeen( key ) )
        {
            out.push_back( shown( key ) + ": " + net( was->second ) + " -> " + net( now ) );
        }
    }

    for( const auto& [key, was] : aBefore )
    {
        if( !aAfter.count( key ) && !was.empty() && !twinSeen( key ) )
            out.push_back( shown( key ) + ": " + was + " -> (gone)" );
    }

    for( const auto& [id, at] : twinAt )
    {
        if( at.second > 0 )
            out[at.first] += " (and in " + std::to_string( at.second ) + " other instance(s))";
    }

    return out;
}


void KICADD_HANDLER_SCH::dropLastEdit( std::vector<kicadd::SCH_EDIT>&& aRedo )
{
    if( !m_undo.empty() )   // the caller checked that pushRecorded() recorded it
    {
        kicadd::SCH_EDIT   edit = std::move( m_undo.back() );
        SchHistoryResponse ignored;
        m_undo.pop_back();
        applyEdit( edit, true, ignored );
    }

    m_redo = std::move( aRedo );
    rebuildConnectivity();
}


// "a: x -> y; b: ..." with at most aMax listed
static std::string listChanges( const std::vector<std::string>& aChanges, size_t aMax = 12 )
{
    std::string out;

    for( size_t i = 0; i < aChanges.size() && i < aMax; ++i )
        out += ( i ? "; " : "" ) + aChanges[i];

    if( aChanges.size() > aMax )
        out += "; ... " + std::to_string( aChanges.size() - aMax ) + " more";

    return out;
}


namespace
{

/// The pin a two-pin symbol draws a plus sign next to (a polarised capacitor: its pins are "1" and
/// "2", the sign is two short lines crossed, or a text), null when it draws none.
const SCH_PIN* plusPin( const SCH_SYMBOL* aSymbol, const SCH_SHEET_PATH& aSheet )
{
    const std::vector<const SCH_PIN*> pins = aSymbol->GetPins( &aSheet );
    const LIB_SYMBOL*           lib = aSymbol->GetLibSymbolRef().get();

    if( pins.size() != 2 || !lib )
        return nullptr;

    std::vector<SEG>        strokes;
    std::optional<VECTOR2I> sign;
    const int               longest = schIUScale.mmToIU( 2.6 );

    for( const SCH_ITEM& item : lib->GetDrawItems() )
    {
        if( item.Type() == SCH_TEXT_T )
        {
            if( static_cast<const SCH_TEXT&>( item ).GetText() == wxS( "+" ) )
                sign = static_cast<const SCH_TEXT&>( item ).GetPosition();
        }
        else if( item.Type() == SCH_SHAPE_T )
        {
            const SCH_SHAPE& shape = static_cast<const SCH_SHAPE&>( item );
            VECTOR2I         a = shape.GetStart(), z = shape.GetEnd();

            if( shape.GetShape() == SHAPE_T::POLY )
            {
                if( shape.GetPolyShape().OutlineCount() != 1 || shape.GetPolyShape().COutline( 0 ).PointCount() != 2 )
                    continue;

                a = shape.GetPolyShape().COutline( 0 ).CPoint( 0 );
                z = shape.GetPolyShape().COutline( 0 ).CPoint( 1 );
            }
            else if( shape.GetShape() != SHAPE_T::SEGMENT )
            {
                continue;
            }

            if( ( a.x == z.x ) != ( a.y == z.y ) && ( z - a ).EuclideanNorm() <= longest )
                strokes.emplace_back( a, z );
        }
    }

    // one across, one upright, as long as each other, crossed at their middles
    const int near_ = schIUScale.mmToIU( 0.06 );

    for( const SEG& h : strokes )
    {
        for( const SEG& v : strokes )
        {
            if( !sign && h.A.y == h.B.y && v.A.x == v.B.x && std::abs( h.Length() - v.Length() ) <= near_
                && ( h.Center() - v.Center() ).EuclideanNorm() <= near_ )
                sign = h.Center();
        }
    }

    if( !sign )
        return nullptr;

    // the pins as the library has them: the symbol's own turn does not matter
    const double d0 = ( pins[0]->GetLocalPosition() - *sign ).EuclideanNorm();
    const double d1 = ( pins[1]->GetLocalPosition() - *sign ).EuclideanNorm();

    if( std::abs( d0 - d1 ) <= near_ )
        return nullptr;

    return d0 < d1 ? pins[0] : pins[1];
}

} // namespace


void KICADD_HANDLER_SCH::packSymbol( SCH_SYMBOL* aSymbol, const SCH_SHEET_PATH& aSheet, bool aWithPins,
                                     SchSymbol& aOut )
{
    aOut.set_ref( str( aSymbol->GetRef( &aSheet ) ) );
    aOut.set_value( str( aSymbol->GetField( FIELD_T::VALUE )->GetText() ) );
    aOut.set_lib_id( str( aSymbol->GetLibId().Format().wx_str() ) );
    aOut.set_footprint( str( aSymbol->GetField( FIELD_T::FOOTPRINT )->GetText() ) );
    aOut.set_x( mm( aSymbol->GetPosition().x ) );
    aOut.set_y( mm( aSymbol->GetPosition().y ) );

    switch( aSymbol->GetOrientationProp() )
    {
    case SYMBOL_ANGLE_90:  aOut.set_rotation( 90 );  break;
    case SYMBOL_ANGLE_180: aOut.set_rotation( 180 ); break;
    case SYMBOL_ANGLE_270: aOut.set_rotation( 270 ); break;
    default:               aOut.set_rotation( 0 );   break;
    }

    aOut.set_unit( aSymbol->GetUnit() );
    aOut.set_units( aSymbol->GetUnitCount() );
    aOut.set_sheet( str( aSheet.PathHumanReadable() ) );

    if( const SCH_FIELD* lcsc = aSymbol->GetField( wxS( "LCSC" ) ) )
        aOut.set_lcsc( str( lcsc->GetText() ) );

    if( !aWithPins )
        return;

    for( const SCH_FIELD& field : aSymbol->GetFields() )
    {
        const bool own = field.GetId() == FIELD_T::DATASHEET || field.GetId() == FIELD_T::DESCRIPTION;

        if( ( field.GetId() == FIELD_T::USER && field.GetName() != wxS( "LCSC" ) ) || ( own && !field.GetText().IsEmpty() && field.GetText() != wxS( "~" ) ) )
            ( *aOut.mutable_fields() )[str( field.GetName() )] = str( field.GetText() );
    }

    if( aSymbol->GetDNP( &aSheet ) )                  aOut.add_attributes( "dnp" );
    if( aSymbol->GetExcludedFromBOM( &aSheet ) )      aOut.add_attributes( "exclude_from_bom" );
    if( aSymbol->GetExcludedFromBoard( &aSheet ) )    aOut.add_attributes( "exclude_from_board" );
    if( aSymbol->GetExcludedFromSim( &aSheet ) )      aOut.add_attributes( "exclude_from_sim" );
    if( aSymbol->GetExcludedFromPosFiles( &aSheet ) ) aOut.add_attributes( "exclude_from_pos" );

    const SCH_PIN* plus = plusPin( aSymbol, aSheet );

    for( SCH_PIN* pin : aSymbol->GetPins( &aSheet ) )
    {
        PIN_AT      at;
        std::string err;
        SchPin*     p = aOut.add_pins();

        if( plus )
            p->set_polarity( pin == plus ? "+" : "-" );

        p->set_number( str( pin->GetNumber() ) );
        p->set_name( str( pin->GetShownName() ) );
        p->set_type( pinType( pin ) );
        p->set_x( mm( pin->GetPosition().x ) );
        p->set_y( mm( pin->GetPosition().y ) );
        p->set_unit( pin->GetUnit() ? pin->GetUnit() : aSymbol->GetUnit() );

        switch( pin->PinDrawOrient( aSymbol->GetTransform() ) )
        {
        case PIN_ORIENTATION::PIN_RIGHT: p->set_side( "left" );  break;
        case PIN_ORIENTATION::PIN_LEFT:  p->set_side( "right" ); break;
        case PIN_ORIENTATION::PIN_UP:    p->set_side( "down" );  break;
        default:                         p->set_side( "up" );    break;
        }

        p->set_net( pinNet( pin, aSheet ) );
        p->set_no_connect( p->net().empty()
                           && ( pin->GetType() == ELECTRICAL_PINTYPE::PT_NC
                                || ( aSheet.LastScreen() && noConnectAt( aSheet.LastScreen(), pin->GetPosition() ) ) ) );
    }
}


HANDLER_RESULT<SchSummary> KICADD_HANDLER_SCH::handleGetSummary( const HANDLER_CONTEXT<GetSchSummary>& aCtx )
{
    if( !schematic() )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNHANDLED, "no schematic open" ) );

    rebuildConnectivity();

    SchSummary            out;
    std::set<std::string> nets;
    int                   unconnected = 0;

    out.set_file( str( m_context->GetCurrentFileName() ) );
    out.set_sheets( (int) schematic()->Hierarchy().size() );

    for( const SCH_SHEET_PATH& sheet : schematic()->Hierarchy() )
    {
        for( SCH_ITEM* item : sheet.LastScreen()->Items().OfType( SCH_SYMBOL_T ) )
        {
            auto* symbol = static_cast<SCH_SYMBOL*>( item );

            if( symbol->IsPower() )
                continue;

            packSymbol( symbol, sheet, aCtx.Request.with_pins(), *out.add_symbols() );

            for( SCH_PIN* pin : symbol->GetPins( &sheet ) )
            {
                std::string net = pinNet( pin, sheet );

                if( !net.empty() )
                    nets.insert( net );
                else if( !noConnectAt( sheet.LastScreen(), pin->GetPosition() ) )
                    unconnected++;
            }
        }
    }

    out.set_nets( (int) nets.size() );
    out.set_unconnected_pins( unconnected );

    for( const SCH_SHEET_PATH& sheet : schematic()->Hierarchy() )
    {
        if( sheet.LastScreen() && sheet.LastScreen()->IsContentModified() )
            out.set_modified( true );
    }

    out.set_agent_paused( kicadd::COPILOT::Get().Paused() );
    out.set_undo_size( (int) m_undo.size() );
    out.set_redo_size( (int) m_redo.size() );

    for( const std::string& name : filesChangedOnDisk() )
        out.add_changed_on_disk( name );

    out.set_project_changed( kicadd::diskstamp::ChangedOnDisk( m_context->Prj().GetProjectFullName() ) );

    for( const SCH_SHEET_PATH& sheet : schematic()->Hierarchy() )
    {
        for( SCH_ITEM* item : sheet.LastScreen()->Items().OfType( SCH_SHEET_T ) )
            packSheet( static_cast<SCH_SHEET*>( item ), sheet, *out.add_sheet_list() );
    }

    return out;
}


HANDLER_RESULT<SchPartResponse> KICADD_HANDLER_SCH::handleAddPart( const HANDLER_CONTEXT<SchAddPart>& aCtx )
{
    if( !schematic() )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNHANDLED, "no schematic open" ) );

    if( auto err = busy() )
        return tl::unexpected( *err );

    const SchAddPart& req = aCtx.Request;
    std::string       note;
    LIB_ID            libId;

    if( !req.lcsc().empty() )
    {
        // Fetching and converting is board code: pcbnew's export, which also saves the
        // footprint, so the symbol's Footprint field resolves.
        KIFACE_KICADD_LCSC_FETCH_SERVICE::Type fetch = nullptr;

        try
        {
            if( KIWAY* kiway = m_context->GetKiway() )
                fetch = GetKifaceService<KIFACE_KICADD_LCSC_FETCH_SERVICE>( kiway->KiFACE( KIWAY::FACE_PCB ) );
        }
        catch( const IO_ERROR& e )
        {
            return tl::unexpected( makeError( ApiStatusCode::AS_UNIMPLEMENTED,
                                              "the PCB module could not be loaded: " + str( e.What() ) ) );
        }

        if( !fetch )
            return tl::unexpected( makeError( ApiStatusCode::AS_UNIMPLEMENTED, "no LCSC support in this build" ) );

        json ask = { { "lcsc", req.lcsc() }, { "project_dir", str( m_context->Prj().GetProjectPath() ) } };
        json ans = json::parse( str( fetch( wx( ask.dump() ), m_context->GetKiway() ) ), nullptr, false );

        if( ans.is_discarded() || !ans.value( "ok", false ) )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                              ans.is_discarded() ? "no answer from the LCSC fetch"
                                                                 : ans.value( "error", std::string() ) ) );

        if( ans.value( "symbol", std::string() ).empty() )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "the LCSC part has no symbol: "
                                                                                     + ans.value( "note", std::string() ) ) );

        libId.Parse( ans.value( "symbol", std::string() ) );
        note = ans.value( "summary", std::string() );

        if( !ans.value( "note", std::string() ).empty() )
            note += " [" + ans.value( "note", std::string() ) + "]";
    }
    else if( libId.Parse( req.lib_id() ) >= 0 || !libId.IsValid() )
    {
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                          "lib_id (\"Library:Symbol\", e.g. \"Device:R\") or lcsc is required" ) );
    }

    // Headless, nothing loads the project's symbol libraries in the background: load the one
    // asked for now. LCSC may have just been written by pcbnew: reload it if the part is new.
    SYMBOL_LIBRARY_ADAPTER* adapter = PROJECT_SCH::SymbolLibAdapter( &m_context->Prj() );
    adapter->LoadOne( libId.GetLibNickname() );
    LIB_SYMBOL* libSymbol = adapter->LoadSymbol( libId );

    if( !libSymbol && !req.lcsc().empty() )
    {
        Pgm().GetLibraryManager().ReloadLibraryEntry( LIBRARY_TABLE_TYPE::SYMBOL, libId.GetLibNickname(),
                                                      LIBRARY_TABLE_SCOPE::PROJECT );
        adapter->LoadOne( libId.GetLibNickname() );
        libSymbol = adapter->LoadSymbol( libId );
    }

    // power:GND, power:+3V3, ...: KiCadD ships no power library, so they are made here
    if( !libSymbol && std::string( libId.GetLibNickname() ) == "power" )
    {
        LIB_ID powerId;
        libSymbol = const_cast<LIB_SYMBOL*>( powerSymbol( str( libId.GetLibItemName() ), powerId ) );

        if( libSymbol )
            libId = powerId;   // "kicadd:GND", the project's own library
    }

    SCH_SHEET_LIST hierarchy = schematic()->Hierarchy();
    wxString       embeddedName;

    // Not in the libraries (an old project whose library is not in the tables here): the
    // schematic's own copy of it, when its symbols already use it (KiCad keeps one in the
    // .kicad_sch). The new symbol shares that copy (same cache name), so nothing is duplicated.
    // (an LCSC symbol just fetched is in its library or nowhere)
    if( !libSymbol && req.lcsc().empty() )
    {
        int variants = 0;
        libSymbol = const_cast<LIB_SYMBOL*>( embeddedCopy( hierarchy, libId, embeddedName, variants ) );

        if( libSymbol )
            note += std::string( note.empty() ? "" : "; " ) + "from the schematic's own copy of " + str( libId.Format().wx_str() )
                    + " (not in the project's libraries)"
                    + ( variants > 1 ? ", the one most of its " + std::to_string( variants ) + " versions are" : "" );
    }

    if( !libSymbol )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                          "symbol " + str( libId.Format().wx_str() ) + " not found"
                                                  + ( req.lcsc().empty() ? notFoundHint( adapter, hierarchy, libId, req.ref() )
                                                                         : std::string() ) ) );

    SCH_SHEET_PATH sheet = *hierarchy.begin();
    std::string    sheetErr;

    if( !req.sheet().empty() )
    {
        std::optional<SCH_SHEET_PATH> asked = findSheet( req.sheet(), sheetErr );

        if( !asked )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, sheetErr ) );

        sheet = *asked;
    }

    SCH_SCREEN* screen = sheet.LastScreen();

    // copies of this sheet: the sheet paths showing this file (the screen's own reference count
    // also counts holders that are no instance, e.g. a sheet just added)
    const auto copies = std::count_if( hierarchy.begin(), hierarchy.end(),
                                       [&]( const SCH_SHEET_PATH& p ) { return p.LastScreen() == screen; } );

    (void) copies;
    int            unit = req.unit() > 0 ? req.unit() : 1;

    // Another unit of a part that is there (U1 unit B of a dual op amp): the same symbol, a unit
    // it has and none of its placed units is
    const wxString givenRef = wx( req.ref() );
    std::vector<std::pair<SCH_SYMBOL*, SCH_SHEET_PATH>> sameRef;

    if( !givenRef.IsEmpty() && !givenRef.EndsWith( wxS( "?" ) ) && wxIsdigit( givenRef.Last() ) )
        sameRef = findSymbols( req.ref() );

    if( !sameRef.empty() )
    {
        SCH_SYMBOL* first = sameRef.front().first;
        std::set<int> used;

        for( const auto& [sym, path] : sameRef )
            used.insert( sym->GetUnitSelection( &path ) );

        std::string usedList;

        for( int u : used )
            usedList += ( usedList.empty() ? "" : ", " ) + std::to_string( u );

        if( first->GetLibId() != libId )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                              req.ref() + " already exists (" + str( first->GetLibId().Format().wx_str() )
                                                      + "); another unit of it takes the same symbol, or give a free reference" ) );

        if( libSymbol->GetUnitCount() < 2 )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, req.ref() + " already exists" ) );

        if( req.unit() <= 0 )
        {
            unit = 0;

            for( int u = 1; u <= libSymbol->GetUnitCount() && !unit; ++u )
                unit = used.count( u ) ? 0 : u;

            if( !unit )
                return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                                  req.ref() + " has all its " + std::to_string( libSymbol->GetUnitCount() )
                                                          + " units placed already" ) );
        }
        else if( used.count( unit ) )
        {
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                              req.ref() + " unit " + std::to_string( unit ) + " is placed already (units placed: "
                                                      + usedList + " of " + std::to_string( libSymbol->GetUnitCount() ) + ")" ) );
        }

        note += std::string( note.empty() ? "" : "; " ) + "unit " + std::to_string( unit ) + " of " + req.ref()
                + " (units placed before: " + usedList + ")";
    }

    if( libSymbol->GetUnitCount() > 0 && unit > libSymbol->GetUnitCount() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                          "unit " + std::to_string( unit ) + " out of range ("
                                                  + std::to_string( libSymbol->GetUnitCount() ) + " units)" ) );

    auto symbol = std::make_unique<SCH_SYMBOL>( *libSymbol, libId, &sheet, unit, 0, VECTOR2I( 0, 0 ) );

    if( !embeddedName.IsEmpty() && embeddedName != libId.Format().wx_str() )
        symbol->SetSchSymbolLibraryName( embeddedName );

    switch( ( ( req.rotation() % 360 ) + 360 ) % 360 )
    {
    case 90:  symbol->SetOrientationProp( SYMBOL_ANGLE_90 );  break;
    case 180: symbol->SetOrientationProp( SYMBOL_ANGLE_180 ); break;
    case 270: symbol->SetOrientationProp( SYMBOL_ANGLE_270 ); break;
    default: break;
    }

    if( !req.value().empty() )
        symbol->SetValueFieldText( wx( req.value() ) );

    if( !req.footprint().empty() )
        symbol->SetFootprintFieldText( wx( req.footprint() ) );

    // The functional block: a hidden field, carried to the footprint by sync_pcb, read by
    // auto_place to keep the block's parts together.
    if( !req.block().empty() )
    {
        SCH_FIELD* field = symbol->GetField( wxS( "Block" ) );

        if( !field )
        {
            field = symbol->AddField( SCH_FIELD( symbol.get(), FIELD_T::USER, wxS( "Block" ) ) );
            field->SetPosition( symbol->GetPosition() );
        }

        field->SetText( wx( req.block() ) );
        field->SetVisible( false );
    }

    // Reference: "R5" as given; "", "R?" or a bare prefix annotated with the next free number.
    wxString ref = wx( req.ref() );

    if( !sameRef.empty() )
    {
        // the part's other units: one value, footprint and fields for all of them
        SCH_SYMBOL* first = sameRef.front().first;
        symbol->SetRef( &sheet, ref );

        if( req.value().empty() )
            symbol->SetValueFieldText( first->GetField( FIELD_T::VALUE )->GetText() );

        if( req.footprint().empty() )
            symbol->SetFootprintFieldText( first->GetField( FIELD_T::FOOTPRINT )->GetText() );

        for( const SCH_FIELD& f : first->GetFields() )
        {
            if( f.IsMandatory() || symbol->GetField( f.GetName() ) )
                continue;

            SCH_FIELD* copy = symbol->AddField( SCH_FIELD( symbol.get(), FIELD_T::USER, f.GetName() ) );
            copy->SetText( f.GetText() );
            copy->SetVisible( f.IsVisible() );
            copy->SetPosition( symbol->GetPosition() );
        }
    }
    else if( !ref.IsEmpty() && !ref.EndsWith( wxS( "?" ) ) && wxIsdigit( ref.Last() ) )
    {

        wxString base;
        wxString error = symbol->BaseRefFromUser( sheet, ref, base, schematic() );

        if( !error.IsEmpty() )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, str( error ) ) );

        symbol->SetRef( &sheet, base );
    }
    else
    {
        if( !ref.IsEmpty() )
            symbol->SetRef( &sheet, ref.EndsWith( wxS( "?" ) ) ? ref : ref + wxS( "?" ) );

        SCH_REFERENCE_LIST existing;
        hierarchy.GetSymbols( existing, symbol->IsPower() ? SYMBOL_FILTER_POWER : SYMBOL_FILTER_NON_POWER );
        existing.SortByReferenceOnly();
        AnnotateNewSymbol( symbol.get(), { sheet }, existing, schematic()->Settings(), &hierarchy );
    }

    // A sheet file used more than once: the part is in every instance, the reference given (or
    // numbered) is the one on the sheet asked; the other instances get their own, as KiCad's
    // annotation numbers a new symbol (another unit takes the reference its part has there)
    if( std::vector<SCH_SHEET_PATH> twins = instancesOf( hierarchy, screen ); twins.size() > 1 )
    {
        std::erase_if( twins, [&]( const SCH_SHEET_PATH& p ) { return p == sheet; } );
        SCH_SYMBOL* first = sameRef.empty() ? nullptr : sameRef.front().first;

        SCH_SYMBOL_INSTANCE there;

        if( first && first->GetInstance( there, twins.front().Path() ) )
        {
            for( const SCH_SHEET_PATH& p : twins )
                symbol->SetRef( &p, first->GetRef( &p, false ) );
        }
        else
        {
            SCH_REFERENCE_LIST existing;
            hierarchy.GetSymbols( existing, symbol->IsPower() ? SYMBOL_FILTER_POWER : SYMBOL_FILTER_NON_POWER );
            existing.AddItem( SCH_REFERENCE( symbol.get(), sheet ) );
            existing.SortByReferenceOnly();

            for( const SCH_SHEET_PATH& p : twins )
                symbol->SetRef( &p, symbol->GetPrefix() + wxS( "?" ) );

            AnnotateNewSymbol( symbol.get(), twins, existing, schematic()->Settings(), &hierarchy );
        }

        std::string refs;

        for( const SCH_SHEET_PATH& p : twins )
        {
            symbol->SetUnitSelection( &p, unit );
            refs += ( refs.empty() ? "" : ", " ) + str( symbol->GetRef( &p, false ) ) + " on "
                    + str( p.PathHumanReadable() );
        }

        note += std::string( note.empty() ? "" : "; " ) + "another part in each instance of "
                + str( wxFileName( screen->GetFileName() ).GetFullName() ) + " (" + std::to_string( twins.size() + 1 )
                + "): " + refs;
    }

    // Position: as asked (snapped to the grid), or the first free slot on the sheet, leaving
    // room around the body for stubs and labels.
    if( req.has_x() && req.has_y() )
    {
        symbol->SetPosition( VECTOR2I( snap( iu( req.x() ) ), snap( iu( req.y() ) ) ) );
    }
    else
    {
        std::vector<BOX2I> taken;

        for( SCH_ITEM* item : screen->Items() )
            taken.push_back( item->GetBoundingBox() );

        BOX2I body = symbol->GetBodyAndPinsBoundingBox();     // at the origin
        body.Inflate( iu( 12.7 ), iu( 7.62 ) );

        const int left = iu( 25.4 ), top = iu( 25.4 );
        const int right = screen->GetPageSettings().GetWidthIU( schIUScale.IU_PER_MILS ) - iu( 25.4 );
        const int bottom = screen->GetPageSettings().GetHeightIU( schIUScale.IU_PER_MILS ) - iu( 40 );
        const int step = iu( 2.54 );
        bool      found = false;
        VECTOR2I  at;

        for( int y = top; y + body.GetHeight() < bottom && !found; y += step )
        {
            for( int x = left; x + body.GetWidth() < right && !found; x += step )
            {
                VECTOR2I anchor( snap( x - body.GetLeft() ), snap( y - body.GetTop() ) );
                BOX2I    box = body;
                box.Move( anchor );

                if( std::none_of( taken.begin(), taken.end(), [&]( const BOX2I& b ) { return b.Intersects( box ); } ) )
                {
                    at = anchor;
                    found = true;
                }
            }
        }

        if( !found )
        {
            // Sheet full: below everything else
            int lowest = top;

            for( const BOX2I& b : taken )
                lowest = std::max( lowest, b.GetBottom() );

            at = VECTOR2I( snap( left - body.GetLeft() ), snap( lowest + iu( 5.08 ) - body.GetTop() ) );
            note += std::string( note.empty() ? "" : "; " ) + "the sheet is full: placed below it";
        }

        symbol->SetPosition( at );
    }

    symbol->AutoplaceFields( screen, AUTOPLACE_AUTO );

    std::map<std::string, std::string> netsBefore, twin;

    if( req.has_x() && req.has_y() )
    {
        rebuildConnectivity();
        netsBefore = pinNets( &twin );
    }

    SCH_SYMBOL* placed = symbol.release();
    kicadd::KICADD_SCH_COMMIT commit( m_context->GetToolManager() );
    commit.Add( placed, screen );
    wxString what = wxString::Format( wxS( "add %s" ), placed->GetRef( &sheet ) );
    pushRecorded( commit, what );

    rebuildConnectivity();
    announce( wxS( "Agent: " ) + what );

    // put down at x / y, its pins may land on others' pins, wires or labels
    if( req.has_x() && req.has_y() )
    {
        std::vector<std::string> landed = netChanges( netsBefore, pinNets(), true, &twin );

        if( !landed.empty() )
            note += std::string( note.empty() ? "" : "; " ) + "warning: placed on existing connections, "
                    + std::to_string( landed.size() ) + " pin net(s) set: " + listChanges( landed )
                    + " (undo {target: schematic}, or sch_move it elsewhere, if not meant)";
    }

    // nothing else checks a Footprint field until sync_pcb
    if( std::string fp = str( placed->GetField( FIELD_T::FOOTPRINT )->GetText() ); !fp.empty() )
    {
        if( std::string problem = kicadd::FootprintProblem( fp ); !problem.empty() )
            note += std::string( note.empty() ? "" : "; " ) + problem + ": sync_pcb will not find it";
    }

    SchPartResponse out;
    packSymbol( placed, sheet, true, *out.mutable_symbol() );
    out.set_note( note );
    return out;
}


HANDLER_RESULT<SchPartResponse> KICADD_HANDLER_SCH::handleGetPart( const HANDLER_CONTEXT<SchGetPart>& aCtx )
{
    if( !schematic() )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNHANDLED, "no schematic open" ) );

    auto symbols = findSymbols( aCtx.Request.ref() );

    if( symbols.empty() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no part " + aCtx.Request.ref() ) );

    rebuildConnectivity();

    SchPartResponse out;
    packSymbol( symbols[0].first, symbols[0].second, true, *out.mutable_symbol() );

    // other units of the same part: their pins too
    for( size_t i = 1; i < symbols.size(); ++i )
    {
        SchSymbol unit;
        packSymbol( symbols[i].first, symbols[i].second, true, unit );

        for( const SchPin& p : unit.pins() )
            *out.mutable_symbol()->add_pins() = p;
    }

    return out;
}


void KICADD_HANDLER_SCH::removeWireRun( SCH_SCREEN* aScreen, SCH_LINE* aSeed, const VECTOR2I* aKeep,
                                        std::set<SCH_ITEM*>& aGone )
{
    std::vector<VECTOR2I> ends;
    std::set<SCH_ITEM*>   run = wireRun( aScreen, aSeed, &ends );
    aGone.insert( run.begin(), run.end() );

    for( const VECTOR2I& end : ends )
    {
        if( aKeep && end == *aKeep )
            continue;

        // what is left at the end: wire ends (a wire passing through counts twice) and pins; not a
        // power symbol's own pin (it only names the net there: it goes with the wire)
        int left = aScreen->GetSheetPin( end ) ? 1 : 0;

        for( SCH_ITEM* item : aScreen->Items().Overlapping( SCH_SYMBOL_T, end ) )
        {
            auto* symbol = static_cast<SCH_SYMBOL*>( item );

            if( symbol->IsPower() || aGone.count( symbol ) || left )
                continue;

            for( SCH_PIN* pin : symbol->GetPins( nullptr ) )
            {
                if( pin->GetPosition() == end )
                {
                    left = 1;
                    break;
                }
            }
        }

        for( SCH_ITEM* item : aScreen->Items().Overlapping( SCH_LINE_T, end ) )
        {
            auto* line = static_cast<SCH_LINE*>( item );

            if( !line->IsWire() || aGone.count( line ) )
                continue;

            if( line->GetStartPoint() == end || line->GetEndPoint() == end )
                left++;
            else if( line->HitTest( end, 0 ) )
                left += 2;
        }

        // a label or power symbol on nothing now goes with the wire; a junction of fewer than three
        if( left == 0 )
        {
            for( SCH_LABEL_BASE* label : labelsAt( aScreen, end ) )
                aGone.insert( label );

            for( SCH_SYMBOL* power : powerSymbolsAt( aScreen, end ) )
                aGone.insert( power );
        }

        if( left < 3 )
        {
            for( SCH_ITEM* item : aScreen->Items().Overlapping( SCH_JUNCTION_T, end ) )
            {
                if( item->GetPosition() == end )
                    aGone.insert( item );
            }
        }
    }
}


int KICADD_HANDLER_SCH::disconnectPin( const PIN_AT& aPin, SCH_COMMIT& aCommit )
{
    std::set<SCH_ITEM*> gone;

    // the whole wire from the pin, through its bends, up to where it meets something (another
    // pin, a junction, a label): a wire left hanging off nothing is no use to anyone
    for( SCH_LINE* wire : wiresEndingAt( aPin.screen, aPin.pos ) )
    {
        if( !gone.count( wire ) )
            removeWireRun( aPin.screen, wire, &aPin.pos, gone );
    }

    for( SCH_LABEL_BASE* label : labelsAt( aPin.screen, aPin.pos ) )
        gone.insert( label );

    for( SCH_SYMBOL* power : powerSymbolsAt( aPin.screen, aPin.pos ) )
    {
        if( power != aPin.symbol )
            gone.insert( power );
    }

    if( SCH_NO_CONNECT* nc = noConnectAt( aPin.screen, aPin.pos ) )
        gone.insert( nc );

    for( SCH_ITEM* item : gone )
        aCommit.Remove( item, aPin.screen );

    return (int) gone.size();
}


HANDLER_RESULT<SchConnectResponse> KICADD_HANDLER_SCH::handleConnect( const HANDLER_CONTEXT<SchConnect>& aCtx )
{
    const SchConnect& req = aCtx.Request;

    if( !req.partial() || req.links_size() < 2 )
        return connectAll( req );

    // partial: all of it if it goes; else each half on its own, down to single pins, so what
    // fits is connected (one undo step per batch that went) and only the pins at fault are said
    SchConnectResponse out;
    int                batches = 0;
    std::vector<std::string> failed;

    std::function<bool( int, int )> attempt = [&]( int aFrom, int aTo ) -> bool
    {
        SchConnect part = req;
        part.clear_links();
        part.set_partial( false );

        for( int i = aFrom; i < aTo; ++i )
            *part.add_links() = req.links( i );

        HANDLER_RESULT<SchConnectResponse> r = connectAll( part );

        if( !r )
        {
            if( aTo - aFrom == 1 )
            {
                failed.push_back( req.links( aFrom ).ref() + "." + req.links( aFrom ).pin() + ": "
                                  + r.error().error_message() );
                return true;
            }

            return false;   // the request itself is bad (a port's direction ...): said once
        }

        if( r->errors_size() == 0 )
        {
            out.set_done( out.done() + r->done() );
            batches += r->done() > 0;

            for( const std::string& w : r->warnings() )
                out.add_warnings( w );

            return true;
        }

        if( aTo - aFrom == 1 )
        {
            const std::string pin = req.links( aFrom ).ref() + "." + req.links( aFrom ).pin();

            for( std::string e : r->errors() )
            {
                // one pin: "nothing connected (all or none)" is that pin only
                if( e.rfind( "nothing connected (all or none): ", 0 ) == 0 )
                    e = pin + ": " + e.substr( 34 );

                failed.push_back( e );
            }

            return true;
        }

        const int mid = ( aFrom + aTo ) / 2;
        return attempt( aFrom, mid ) && attempt( mid, aTo );
    };

    if( !attempt( 0, req.links_size() ) )
        return connectAll( req );   // its error, as without partial

    for( const std::string& f : failed )
        out.add_errors( f );

    if( out.done() > 0 )
        out.set_history_label( "connect " + std::to_string( out.done() ) + " pin(s) in " + std::to_string( batches )
                               + " edit(s)" );

    if( !failed.empty() )
        out.add_warnings( "partial: " + std::to_string( out.done() ) + " connected, " + std::to_string( failed.size() )
                          + " not (the errors); "
                          + ( batches > 1 ? "undo takes them back one edit at a time (" + std::to_string( batches ) + " edits)"
                                          : std::string( "one undo takes them back" ) ) );

    return out;
}


HANDLER_RESULT<SchConnectResponse> KICADD_HANDLER_SCH::connectAll( const SchConnect& aReq )
{
    if( !schematic() )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNHANDLED, "no schematic open" ) );

    if( auto err = busy() )
        return tl::unexpected( *err );

    rebuildConnectivity();

    SchConnectResponse out;
    kicadd::KICADD_SCH_COMMIT commit( m_context->GetToolManager() );
    int                added = 0;

    // ports: "VOUT" or "VOUT:output"
    std::map<std::string, LABEL_FLAG_SHAPE> ports;

    for( const std::string& port : aReq.ports() )
    {
        size_t           colon = port.find( ':' );
        std::string      name = port.substr( 0, colon );
        LABEL_FLAG_SHAPE shape = LABEL_FLAG_SHAPE::L_BIDI;

        if( colon != std::string::npos && !shapeOf( port.substr( colon + 1 ), shape ) )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                              "port " + port + ": direction is input, output, bidirectional, "
                                              "tri_state or passive" ) );

        ports[name] = shape;
    }

    std::set<SCH_SHEET*> modifiedSheets;
    std::set<std::string> power( aReq.power().begin(), aReq.power().end() );
    SCH_REFERENCE_LIST    powerRefs;

    if( power.count( "PWR_FLAG" ) )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                          "PWR_FLAG is no net: sch_add_part lib_id power:PWR_FLAG, then connect its "
                                          "pin 1 to the net it flags (\"+5V\": [\"#FLG01.1\", ...])" ) );

    if( !power.empty() )
        schematic()->Hierarchy().GetSymbols( powerRefs, SYMBOL_FILTER_POWER );

    std::map<std::string, std::string> asked;   // REF.PIN -> net, in this call (the pin's number)
    std::set<SCH_SCREEN*>              askedScreens;

    // REF.NUMBER for a symbol's pin (whether asked by number or by name), else REF.PIN as given
    auto pinKey = []( const SchPinNet& aLink, const PIN_AT& aAt )
    {
        return aAt.pin && !aAt.sheetPin ? aLink.ref() + "." + str( aAt.pin->GetNumber() )
                                        : aLink.ref() + "." + aLink.pin();
    };
    std::map<std::string, std::string>       twin;      // the same pin in other instances
    const std::map<std::string, std::string> netsBefore = pinNets( &twin );   // to see what it joined
    std::vector<std::pair<SCH_SCREEN*, BOX2I>> textPlaced;   // the labels / power symbols made here

    // the stubs made here (not on the screen until the commit): a later stub must not run into
    // one of them, or an asked net joins another without a word
    struct STUB_PLACED
    {
        SCH_SCREEN* screen;
        SEG         seg;
        std::string who;   // "C3.2 (+1V8)"
    };

    std::vector<STUB_PLACED> stubsPlaced;

    auto placedAt = [&]( SCH_SCREEN* aScreen, const VECTOR2I& aPos ) -> const STUB_PLACED*
    {
        for( const STUB_PLACED& st : stubsPlaced )
        {
            if( st.screen == aScreen && st.seg.Distance( aPos ) == 0 )
                return &st;
        }

        return nullptr;
    };

    // every pin's net now, before this call changes anything (the connectivity is not current
    // once the first wires are in)
    std::map<std::string, std::string> netNow;

    for( const SchPinNet& link : aReq.links() )
    {
        PIN_AT      at;
        std::string err;

        if( findPin( link.ref(), link.pin(), at, err ) )
            netNow[pinKey( link, at )] = pinNet( at.item, at.sheet );
    }

    for( const SchPinNet& link : aReq.links() )
    {
        PIN_AT      at;
        std::string err;
        std::string label = link.ref() + "." + link.pin();

        if( link.net().empty() )
        {
            out.add_errors( label + ": no net given" );
            continue;
        }

        // "/CH1/OUT" is a net named after a sheet's port: a label can't take that name (KiCad
        // keeps the "/" as text, a new net "{slash}CH1{slash}OUT")
        if( link.net().find( '/' ) != std::string::npos )
        {
            out.add_errors( label + ": " + link.net() + " has a \"/\": a net named after its sheet path; a label "
                            "of that name would be another net. Give the nets labels of plain names (sch_netlist "
                            "shows which pins are on it)" );
            continue;
        }

        if( !findPin( link.ref(), link.pin(), at, err ) )
        {
            out.add_errors( err );
            continue;
        }

        // a pin given by name ("D1.K") is checked afterwards by its number, as pinNets() keys it
        label = pinKey( link, at );

        // the same pin twice in this call: its wire is not in the connectivity yet
        if( auto seen = asked.find( label ); seen != asked.end() )
        {
            if( seen->second != link.net() )
                out.add_errors( label + " is given for two nets: " + seen->second + " and " + link.net() );

            continue;
        }

        asked[label] = link.net();
        askedScreens.insert( at.screen );

        bool        wantNc = link.net() == "NC";
        std::string current = netNow[label];

        if( wantNc )
        {
            if( noConnectAt( at.screen, at.pos ) )
            {
                out.set_done( out.done() + 1 );     // already
                continue;
            }

            if( !current.empty() || occupied( at.screen, at.pos ) && !wiresEndingAt( at.screen, at.pos ).empty() )
            {
                out.add_errors( label + " is on net " + ( current.empty() ? "?" : current )
                                + "; sch_disconnect it first" );
                continue;
            }

            commit.Add( new SCH_NO_CONNECT( at.pos ), at.screen );
            out.set_done( out.done() + 1 );
            added++;
            continue;
        }

        if( noConnectAt( at.screen, at.pos ) )
        {
            out.add_errors( label + " has a no-connect flag; sch_disconnect it first" );
            continue;
        }

        if( !wiresEndingAt( at.screen, at.pos ).empty() || !labelsAt( at.screen, at.pos ).empty() )
        {
            if( current == link.net() || current == "/" + link.net() )
                out.set_done( out.done() + 1 );     // same net again: nothing to do
            else if( !current.empty() )
                out.add_errors( label + " is already on net " + current + "; sch_disconnect it first" );
            else
                out.add_errors( label + " has a wire on it that reaches no net (a stub with no label or other pin); "
                                "sch_disconnect it first" );

            continue;
        }

        // Stub end: 2.54 mm out, further if that point is taken (another pin's stub, a label) or
        // the label's text would lie over other text or a part (a neighbour's reference, a label)
        const bool isPower = power.count( link.net() ) > 0;

        auto textBox = [&]( const VECTOR2I& aEnd ) -> BOX2I
        {
            if( isPower )   // a power symbol: about 2.54 mm across, out from the stub's end
            {
                BOX2I box( aEnd + at.out * ( STUB / 2 ) - VECTOR2I( STUB / 2, STUB / 2 ), VECTOR2I( STUB, STUB ) );
                box.Merge( aEnd );
                return box;
            }

            SCH_LABEL probe( aEnd, wx( link.net() ) );
            probe.SetSpinStyle( at.out.x < 0 ? SPIN_STYLE::LEFT : at.out.x > 0 ? SPIN_STYLE::RIGHT
                                : at.out.y < 0 ? SPIN_STYLE::UP : SPIN_STYLE::BOTTOM );
            return probe.GetBoundingBox();
        };

        auto clashes = [&]( const BOX2I& aBox )
        {
            BOX2I inner = aBox;
            inner.Inflate( -schIUScale.MilsToIU( 5 ) );   // touching is fine

            for( const auto& [screen, box] : textPlaced )
            {
                if( screen == at.screen && box.Intersects( inner ) )
                    return true;
            }

            for( SCH_ITEM* item : at.screen->Items().Overlapping( inner ) )
            {
                if( item->Type() == SCH_LABEL_T || item->Type() == SCH_GLOBAL_LABEL_T || item->Type() == SCH_HIER_LABEL_T )
                {
                    if( item->GetBoundingBox().Intersects( inner ) )
                        return true;
                }
                else if( item->Type() == SCH_SYMBOL_T )
                {
                    auto* sym = static_cast<SCH_SYMBOL*>( item );

                    if( sym->GetBodyBoundingBox().Intersects( inner ) )
                        return true;

                    for( SCH_FIELD& field : sym->GetFields() )
                    {
                        if( field.IsVisible() && !field.GetText().IsEmpty()
                            && field.GetBoundingBox().Intersects( inner ) )
                            return true;
                    }
                }
            }

            return false;
        };

        VECTOR2I end;
        bool     free = false;
        std::optional<VECTOR2I> firstFree;
        std::string             blocker;   // what is in the way out of the pin

        for( int k = 1; k <= 6 && !free; ++k )
        {
            end = at.pos + at.out * ( STUB * k );

            // the wire must not pass another pin's end or a wire / label on its way (it would
            // connect them), nor a stub made earlier in this call: every half step out to the end
            bool through = false;

            for( int h = 1; h <= 2 * k && !through; ++h )
            {
                const VECTOR2I p = at.pos + at.out * ( STUB * h / 2 );

                if( const STUB_PLACED* st = placedAt( at.screen, p ) )
                {
                    through = true;
                    blocker = "the stub of " + st->who + " made in this call, at " + mmPt( p );
                }
                else if( occupied( at.screen, p ) )
                {
                    through = true;
                    blocker = "a pin, wire or label at " + mmPt( p );
                }
            }

            if( through )
                break;   // further out passes it too

            if( !firstFree )
                firstFree = end;

            free = !clashes( textBox( end ) );
        }

        if( !free && firstFree )
        {
            // no clear spot: the nearest free one, said
            end = *firstFree;
            out.add_warnings( label + ": the " + std::string( isPower ? "power symbol" : "label" ) + " " + link.net()
                              + " overlaps other text or a part there (sch_move the part to make room)" );
        }
        else if( !free )
        {
            out.add_errors( label + " (" + link.net() + "): no free spot for a label next to the pin: "
                            + ( blocker.empty() ? std::string( "something" ) : blocker )
                            + " is in the way out (sch_move the part, or connect it in another call)" );
            continue;
        }

        textPlaced.emplace_back( at.screen, textBox( end ) );
        stubsPlaced.push_back( { at.screen, SEG( at.pos, end ), label + " (" + link.net() + ")" } );

        auto            port = ports.find( link.net() );
        SCH_LABEL_BASE* netLabel = nullptr;

        if( isPower )
        {
            // a power symbol at the stub's end: a global net, the KiCad way for supplies
            SCH_SYMBOL* sym = newPowerSymbol( link.net(), end, at.out, at.sheet, powerRefs );

            if( !sym )
            {
                out.add_errors( label + ": could not make a power symbol for " + link.net() );
                continue;
            }

            auto* wire = new SCH_LINE( at.pos, LAYER_WIRE );
            wire->SetEndPoint( end );
            commit.Add( wire, at.screen );
            commit.Add( sym, at.screen );
            out.set_done( out.done() + 1 );
            added++;
            continue;
        }

        if( port != ports.end() )
        {
            // A port of the pin's sheet: a hierarchical label here, a sheet pin of the same name
            // on the sheet's symbol on the parent
            if( at.sheet.size() < 2 )
            {
                out.add_errors( label + ": " + link.net() + " can't be a port: the pin is on the root sheet" );
                continue;
            }

            // every instance's sheet symbol of a file used more than once gets the sheet pin
            for( const SCH_SHEET_PATH& inst : instancesOf( schematic()->Hierarchy(), at.screen ) )
            {
                SCH_SHEET_PATH parent = inst;
                parent.pop_back();
                SCH_SHEET* owner = inst.Last();

                if( owner->HasPin( wx( link.net() ) ) )
                    continue;

                if( modifiedSheets.insert( owner ).second )
                    commit.Modify( owner, parent.LastScreen() );

                addSheetPin( owner, wx( link.net() ), port->second );
            }

            auto* hier = new SCH_HIERLABEL( end, wx( link.net() ) );
            hier->SetShape( port->second );
            netLabel = hier;
        }
        else if( aReq.global() )
        {
            netLabel = new SCH_GLOBALLABEL( end, wx( link.net() ) );
        }
        else
        {
            netLabel = new SCH_LABEL( end, wx( link.net() ) );
        }

        auto* wire = new SCH_LINE( at.pos, LAYER_WIRE );
        wire->SetEndPoint( end );
        commit.Add( wire, at.screen );

        // text runs away from the pin
        if( at.out.x < 0 )
            netLabel->SetSpinStyle( SPIN_STYLE::LEFT );
        else if( at.out.x > 0 )
            netLabel->SetSpinStyle( SPIN_STYLE::RIGHT );
        else if( at.out.y < 0 )
            netLabel->SetSpinStyle( SPIN_STYLE::UP );
        else
            netLabel->SetSpinStyle( SPIN_STYLE::BOTTOM );

        commit.Add( netLabel, at.screen );
        out.set_done( out.done() + 1 );
        added++;
    }

    // all or none: with an error nothing is connected, so a retry after the fix does not meet
    // half of it already done
    if( added && out.errors_size() > 0 )
    {
        commit.Revert();
        out.add_warnings( "nothing connected (all or none): fix the error(s) and call again; " + std::to_string( added )
                          + " other pin(s) were fine" );
        out.set_done( 0 );
        added = 0;
        return out;
    }

    if( added )
    {
        out.set_history_label( "connect " + std::to_string( added ) + " pin" + ( added > 1 ? "s" : "" ) );
        std::vector<kicadd::SCH_EDIT> redo = std::move( m_redo );
        m_redo.clear();
        const bool recorded = pushRecorded( commit, wx( out.history_label() ) );
        rebuildConnectivity();

        if( !recorded )
            m_redo = std::move( redo );

        // All or none, also for what the stubs and symbols touched: a stub end, label or power
        // symbol put down on a neighbour's pin or wire joins it without a word. Refused, undone.
        const std::map<std::string, std::string> netsAfter = pinNets();
        std::vector<std::string>                 wrong;

        auto last = []( const std::string& aNet )
        {
            return aNet.substr( aNet.rfind( '/' ) == std::string::npos ? 0 : aNet.rfind( '/' ) + 1 );
        };

        auto shown = []( const std::string& aNet ) { return aNet.empty() ? std::string( "(none)" ) : aNet; };

        std::map<std::string, std::string> netOfAsked;   // the net each asked name ended on
        std::map<std::string, std::vector<std::string>> touched;   // "GND -> +1V8": pins not asked
        std::map<std::string, std::vector<std::string>> joined;    // "+5V|+1V8": pins asked +5V, on +1V8

        // a pin asked in a sheet file used more than once is asked in every instance: the same
        // stub and label are there (a local label: a net per instance)
        std::map<std::string, std::string> askedAll = asked, askedTwin;

        for( const auto& [key, net] : asked )
            if( auto t = twin.find( key ); t != twin.end() )
                askedTwin[t->second] = net;

        for( const auto& [key, id] : twin )
            if( auto t = askedTwin.find( id ); t != askedTwin.end() )
                askedAll.emplace( key, t->second );

        for( const auto& [key, now] : netsAfter )
        {
            auto        was = netsBefore.find( key );
            std::string before = was == netsBefore.end() ? std::string() : was->second;
            auto        ask = askedAll.find( key );

            if( ask != askedAll.end() && ask->second == "NC" )
            {
                continue;   // a no-connect flag
            }
            else if( ask != askedAll.end() )
            {
                // a port's net may take the parent's name; others are named as asked
                if( !ports.count( ask->second ) && last( now ) != ask->second )
                    joined[ask->second + "|" + shown( now )].push_back( key );

                // a local label is a net per sheet: "/A/N1" and "/B/N1" are two, as asked
                const std::string scope = now.substr( 0, now.size() - last( now ).size() );
                auto [it, fresh] = netOfAsked.emplace( scope + ask->second, now );

                if( !fresh && it->second != now )
                    wrong.push_back( key + ": " + ask->second + " is on two nets (" + it->second + ", " + shown( now ) + ")" );
            }
            else if( now != before && before.empty() )
            {
                // a pin not asked for, on no net before, is one a stub, label or symbol landed on.
                // (One already on a net may be renamed by what was asked: a sheet pin, a power
                // symbol's pin; two asked nets made one are caught above.)
                touched[shown( before ) + " -> " + shown( now )].push_back( key );
            }
        }

        // what touched what first (a pin not asked for, joined by a stub / label / symbol), then
        // one line per pair of nets made one, not one per pin
        std::vector<std::string> causes;

        for( const auto& [pair, pins] : joined )
        {
            const std::string want = pair.substr( 0, pair.find( '|' ) ), got = pair.substr( pair.find( '|' ) + 1 );
            std::string       some;

            for( size_t i = 0; i < pins.size() && i < 4; ++i )
                some += ( i ? " " : "" ) + pins[i];

            causes.push_back( want + " and " + got + " made one net: " + std::to_string( pins.size() ) + " pin(s) asked "
                              + want + " ended on " + got + " (" + some + ( pins.size() > 4 ? " ..." : "" ) + ")" );
        }

        for( const auto& [change, pins] : touched )
        {
            std::string some;

            for( size_t i = 0; i < pins.size() && i < 4; ++i )
                some += ( i ? " " : "" ) + pins[i];

            wrong.insert( wrong.begin(), "a pin not asked for was joined, " + change + " for " + std::to_string( pins.size() )
                                         + " pin(s) (" + some + ( pins.size() > 4 ? " ..." : "" ) + ")" );
        }

        wrong.insert( wrong.end(), causes.begin(), causes.end() );

        std::map<std::string, std::string> askedOfNet;

        for( const auto& [name, net] : netOfAsked )
        {
            auto [it, fresh] = askedOfNet.emplace( net, name );

            if( !fresh && !net.empty() )
                wrong.push_back( last( name ) + " and " + last( it->second ) + " ended on one net, " + net );
        }

        if( !wrong.empty() )
        {
            if( recorded )
                dropLastEdit( std::move( redo ) );

            out.add_errors( "nothing connected (all or none): the stubs, labels or power symbols would join other "
                            "nets: " + listChanges( wrong, 8 )
                            + ". Move the parts apart (sch_move) or connect fewer pins at a time" );
            out.set_done( 0 );
            out.clear_history_label();
            return out;
        }

        announce( wxS( "Agent: " ) + wx( out.history_label() ) );

        for( SCH_SCREEN* screen : askedScreens )
        {
            if( std::string shared = sharedNote( schematic()->Hierarchy(), screen ); !shared.empty() )
                out.add_notes( "connected " + shared + " (a local label is a net per instance: /<sheet>/NAME; "
                               "a power symbol or global label joins them all)" );
        }

        // the nets asked for: one a power symbol renames (and joins to others) is said here
        std::set<std::string> askedNets;

        for( const SchPinNet& link : aReq.links() )
            askedNets.insert( link.net() );

        for( const std::string& w : overruledLabels( schematic() ) )
            for( const std::string& n : askedNets )
                if( w.rfind( "label " + n + " (", 0 ) == 0 )
                {
                    out.add_warnings( w );
                    break;
                }
    }
    else
    {
        commit.Revert();
    }

    return out;
}


HANDLER_RESULT<SchConnectResponse> KICADD_HANDLER_SCH::handleDisconnect( const HANDLER_CONTEXT<SchDisconnect>& aCtx )
{
    if( !schematic() )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNHANDLED, "no schematic open" ) );

    if( auto err = busy() )
        return tl::unexpected( *err );

    SchConnectResponse out;
    kicadd::KICADD_SCH_COMMIT commit( m_context->GetToolManager() );
    int                removed = 0;

    // the groups on no part already there (a PWR_FLAG with its GND symbol, on purpose): not said
    // after as left by these pins
    std::set<SCH_SCREEN*> before;
    std::set<SCH_ITEM*>   there;

    for( const SchPinNet& p : aCtx.Request.pins() )
    {
        PIN_AT      at;
        std::string err;

        if( !findPin( p.ref(), p.pin(), at, err ) || !before.insert( at.screen ).second )
            continue;

        std::vector<ISLAND> found;
        islands( at.sheet, found );

        for( const ISLAND& island : found )
        {
            for( SCH_ITEM* m : island.members )
            {
                if( m->Type() == SCH_SYMBOL_T )
                    there.insert( m );
            }
        }
    }

    for( const SchPinNet& p : aCtx.Request.pins() )
    {
        PIN_AT      at;
        std::string err;

        if( !findPin( p.ref(), p.pin(), at, err ) )
        {
            out.add_errors( err );
            continue;
        }

        int n = disconnectPin( at, commit );
        removed += n;

        if( n )
        {
            out.set_done( out.done() + 1 );

            if( std::string shared = sharedNote( schematic()->Hierarchy(), at.screen );
                !shared.empty() && out.notes_size() < 4 )
                out.add_notes( p.ref() + "." + p.pin() + ": " + shared );
        }
    }

    if( removed )
    {
        out.set_history_label( "disconnect " + std::to_string( out.done() ) + " pin(s)" );
        pushRecorded( commit, wx( out.history_label() ) );
        rebuildConnectivity();
        announce( wxS( "Agent: " ) + wx( out.history_label() ) );

        // what the pins leave on nothing (a power symbol with its own wire and label): said, for
        // sch_delete dangling (beta.23)
        std::set<SCH_SCREEN*> done;

        for( const SchPinNet& p : aCtx.Request.pins() )
        {
            PIN_AT      at;
            std::string err;

            if( !findPin( p.ref(), p.pin(), at, err ) || !done.insert( at.screen ).second )
                continue;

            std::vector<ISLAND> left;
            islands( at.sheet, left );

            for( const ISLAND& island : left )
            {
                const bool old = std::all_of( island.members.begin(), island.members.end(), [&]( SCH_ITEM* m )
                                              { return m->Type() != SCH_SYMBOL_T || there.count( m ); } );

                if( !old && island.global.empty() && island.drives.empty() && out.warnings_size() < 6 )
                    out.add_warnings( "left connected to no part " + island.what + ": sch_delete dangling=true removes it" );
            }
        }
    }
    else
    {
        commit.Revert();
    }

    return out;
}


HANDLER_RESULT<SchNetlist> KICADD_HANDLER_SCH::handleGetNetlist( const HANDLER_CONTEXT<GetSchNetlist>& aCtx )
{
    if( !schematic() )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNHANDLED, "no schematic open" ) );

    rebuildConnectivity();

    // Sets: a pin shared by the units of a symbol (the supply pins of a 74HC125) comes back
    // from every unit; it is one pin on the net, as in KiCad's own netlist.
    std::map<std::string, std::set<std::string>> nets;
    std::set<std::string>                        unconnected, noConnect;
    SchNetlist                                   out;

    for( const SCH_SHEET_PATH& sheet : schematic()->Hierarchy() )
    {
        for( SCH_ITEM* item : sheet.LastScreen()->Items().OfType( SCH_SYMBOL_T ) )
        {
            auto* symbol = static_cast<SCH_SYMBOL*>( item );

            if( symbol->IsPower() )
                continue;

            std::string ref = str( symbol->GetRef( &sheet ) );

            // virtual symbols (#PWR, #FLG) are no parts, also when the power flag is missing
            if( ref.empty() || ref[0] == '#' )
                continue;

            for( SCH_PIN* pin : symbol->GetPins( &sheet ) )
            {
                std::string net = pinNet( pin, sheet );
                std::string name = ref + "." + str( pin->GetNumber() );

                if( !net.empty() )
                    nets[net].insert( name );
                else if( noConnectAt( sheet.LastScreen(), pin->GetPosition() ) || pin->GetType() == ELECTRICAL_PINTYPE::PT_NC )
                    noConnect.insert( name );
                else
                    unconnected.insert( name );
            }
        }
    }

    // one net asked for: by the shared rules (common/kicadd_names.h), refused with the candidates
    // or the closest names when it resolves to none
    std::string only;

    if( !aCtx.Request.net().empty() )
    {
        std::vector<std::string> names;

        for( const auto& [name, pins] : nets )
            names.push_back( name );

        kicadd::names::RESOLVED r = kicadd::names::Resolve( names, aCtx.Request.net() );

        if( r.index < 0 )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, r.error ) );

        only = names[r.index];
    }

    for( auto& [name, pins] : nets )
    {
        if( !only.empty() && name != only )
            continue;

        SchNet* n = out.add_nets();
        n->set_name( name );

        for( const std::string& p : pins )
            n->add_pins( p );
    }

    if( aCtx.Request.net().empty() )
    {
        for( const std::string& p : unconnected )
            out.add_unconnected( p );

        for( const std::string& p : noConnect )
            out.add_no_connect( p );
    }

    return out;
}


void KICADD_HANDLER_SCH::islands( const SCH_SHEET_PATH& aSheet, std::vector<ISLAND>& aOut )
{
    // Groups by geometry (the connectivity engine in use keeps no item groups): wires joined end
    // to end or an end on another's middle, and whatever sits on a wire or on the same point. On
    // the safe side: a pin anywhere on a wire counts as on it (fewer groups look loose).
    SCH_SCREEN* screen = aSheet.LastScreen();

    struct NODE { SCH_ITEM* item; std::vector<VECTOR2I> points; };
    std::vector<NODE>  nodes;
    std::vector<int>   parent;
    std::vector<int>   wireNodes;

    for( SCH_ITEM* item : screen->Items() )
    {
        NODE n{ item, {} };

        switch( item->Type() )
        {
        case SCH_LINE_T:
        {
            auto* l = static_cast<SCH_LINE*>( item );

            if( !l->IsWire() && !l->IsBus() )
                continue;

            n.points = { l->GetStartPoint(), l->GetEndPoint() };
            break;
        }

        case SCH_SYMBOL_T:
            for( SCH_PIN* pin : static_cast<SCH_SYMBOL*>( item )->GetPins( &aSheet ) )
                n.points.push_back( pin->GetPosition() );

            break;

        case SCH_LABEL_T:
        case SCH_GLOBAL_LABEL_T:
        case SCH_HIER_LABEL_T:
        case SCH_JUNCTION_T:
        case SCH_BUS_WIRE_ENTRY_T:
        case SCH_BUS_BUS_ENTRY_T:
            n.points = item->GetConnectionPoints();
            break;

        case SCH_SHEET_T:
            for( SCH_SHEET_PIN* sp : static_cast<SCH_SHEET*>( item )->GetPins() )
                n.points.push_back( sp->GetPosition() );

            break;

        default:
            continue;
        }

        if( item->Type() == SCH_LINE_T )
            wireNodes.push_back( (int) nodes.size() );

        parent.push_back( (int) nodes.size() );
        nodes.push_back( std::move( n ) );
    }

    std::function<int( int )> root = [&]( int i ) { return parent[i] == i ? i : parent[i] = root( parent[i] ); };
    auto join = [&]( int a, int b ) { parent[root( a )] = root( b ); };

    // the same point
    std::map<std::pair<int, int>, int> at;

    for( int i = 0; i < (int) nodes.size(); ++i )
    {
        for( const VECTOR2I& p : nodes[i].points )
        {
            auto [it, fresh] = at.emplace( std::make_pair( p.x, p.y ), i );

            if( !fresh )
                join( i, it->second );
        }
    }

    // on a wire's middle
    for( int w : wireNodes )
    {
        auto* wire = static_cast<SCH_LINE*>( nodes[w].item );

        for( const auto& [p, i] : at )
        {
            if( i != w && root( i ) != root( w ) && wire->HitTest( VECTOR2I( p.first, p.second ), 0 ) )
                join( i, w );
        }
    }

    std::map<int, std::vector<int>> groups;

    for( int i = 0; i < (int) nodes.size(); ++i )
        groups[root( i )].push_back( i );

    for( auto& [r, members] : groups )
    {
        bool                  carries = false;
        ISLAND                island;
        std::set<std::string> names, globals, drivers;

        for( int i : members )
        {
            SCH_ITEM* m = nodes[i].item;

            switch( m->Type() )
            {
            case SCH_SYMBOL_T:
                if( auto* sym = static_cast<SCH_SYMBOL*>( m ); sym->IsPower() )
                {
                    island.members.push_back( m );
                    const std::string name = str( sym->GetValue( &aSheet, FOR_GUI ) );
                    names.insert( name );
                    island.powers++;

                    // a PWR_FLAG (its pin a power output): put there to tell ERC the net is driven
                    for( SCH_PIN* pin : sym->GetPins( &aSheet ) )
                    {
                        if( pin->GetType() == ELECTRICAL_PINTYPE::PT_POWER_OUT )
                        {
                            drivers.insert( name );
                            break;
                        }
                    }
                }
                else
                {
                    carries = true;
                }

                break;

            case SCH_SHEET_T:
            case SCH_HIER_LABEL_T:
            case SCH_BUS_WIRE_ENTRY_T:
            case SCH_BUS_BUS_ENTRY_T:
                carries = true;
                break;

            case SCH_GLOBAL_LABEL_T:
                globals.insert( str( static_cast<SCH_LABEL_BASE*>( m )->GetText() ) );
                break;

            case SCH_LABEL_T:
                island.members.push_back( m );
                names.insert( str( static_cast<SCH_LABEL_BASE*>( m )->GetText() ) );
                island.labels++;
                break;

            case SCH_LINE_T:
                if( static_cast<SCH_LINE*>( m )->IsBus() )
                    carries = true;
                else
                    island.members.push_back( m ), island.wires++;

                break;

            default:   // junctions
                island.members.push_back( m );
                break;
            }
        }

        // a lone wire or label is the loose-wire / label pass's to judge
        if( carries || island.powers == 0 )
            continue;

        std::string list;

        for( const std::string& n : names )
            list += ( list.empty() ? "" : ", " ) + n;

        for( const std::string& n : globals )
            island.global += ( island.global.empty() ? "" : ", " ) + n;

        for( const std::string& n : drivers )
            island.drives += ( island.drives.empty() ? "" : ", " ) + n;

        const int p = island.powers, w = island.wires, l = island.labels;
        SCH_ITEM* first = *std::find_if( island.members.begin(), island.members.end(),
                                         []( SCH_ITEM* m ) { return m->Type() == SCH_SYMBOL_T; } );
        island.what = "at " + mmPt( first->GetPosition() ) + ": " + std::to_string( p ) + " power symbol(s)"
                      + ( w ? ", " + std::to_string( w ) + " wire(s)" : "" )
                      + ( l ? ", " + std::to_string( l ) + " label(s)" : "" )
                      + ( list.empty() ? "" : " (" + list + ")" );
        aOut.push_back( std::move( island ) );
    }
}

HANDLER_RESULT<SchConnectResponse> KICADD_HANDLER_SCH::handleDeleteParts( const HANDLER_CONTEXT<SchDeleteParts>& aCtx )
{
    if( !schematic() )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNHANDLED, "no schematic open" ) );

    if( auto err = busy() )
        return tl::unexpected( *err );

    SchConnectResponse out;
    kicadd::KICADD_SCH_COMMIT commit( m_context->GetToolManager() );
    bool               sheetsGone = false;
    int                wires = 0, labels = 0, sheetsN = 0, partsN = 0, powers = 0;
    const SCH_SHEET_LIST hierarchy = schematic()->Hierarchy();

    if( !aCtx.Request.wires().empty() || aCtx.Request.dangling() )
    {
        std::string                   sheetErr;
        std::optional<SCH_SHEET_PATH> sheet = findSheet( aCtx.Request.sheet(), sheetErr );

        if( !sheet )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, sheetErr ) );

        SCH_SCREEN*         screen = sheet->LastScreen();
        std::set<SCH_ITEM*> gone;

        for( const SchPoint& p : aCtx.Request.wires() )
        {
            VECTOR2I  at( iu( p.x() ), iu( p.y() ) );
            SCH_LINE* hit = nullptr;

            // on the wire, or within half a grid step of it
            for( int slop : { 0, iu( 0.635 ) } )
            {
                hit = screen->GetWire( at, slop );

                if( hit )
                    break;
            }

            char where[64];
            std::snprintf( where, sizeof( where ), "%g,%g", p.x(), p.y() );

            if( !hit )
                out.add_errors( std::string( "no wire at " ) + where );
            else if( gone.count( hit ) )
                continue;
            else
            {
                removeWireRun( screen, hit, nullptr, gone );
                wires++;
            }
        }

        if( aCtx.Request.dangling() )
        {
            // a run with an end on nothing at all: no pin, wire, label, sheet pin or no-connect
            for( SCH_ITEM* item : screen->Items().OfType( SCH_LINE_T ) )
            {
                auto* line = static_cast<SCH_LINE*>( item );

                if( !line->IsWire() || gone.count( line ) )
                    continue;

                // zero length (a pin moved onto its far end): connects nothing, shows as a dot
                if( line->GetStartPoint() == line->GetEndPoint() )
                {
                    gone.insert( line );
                    wires++;
                    continue;
                }

                std::vector<VECTOR2I> ends;
                std::set<SCH_ITEM*>   run = wireRun( screen, line, &ends );
                bool                  loose = false;

                for( const VECTOR2I& end : ends )
                {
                    int touching = 0;

                    for( SCH_ITEM* other : screen->Items().Overlapping( end ) )
                    {
                        if( run.count( other ) || other->Type() == SCH_SHEET_T )
                            continue;

                        if( other->Type() == SCH_LINE_T )
                        {
                            if( static_cast<SCH_LINE*>( other )->IsWire()
                                && static_cast<SCH_LINE*>( other )->HitTest( end, 0 ) )
                                touching++;
                        }
                        else if( other->Type() == SCH_SYMBOL_T )
                        {
                            if( screen->GetPin( end, nullptr, true ) )
                                touching++;
                        }
                        // only what connects: an ERC marker sits right on the loose end it reports
                        // (run_erc before dangling made every run look joined), text and graphics too
                        else if( other->GetPosition() == end && other->Type() != SCH_JUNCTION_T
                                 && other->IsConnectable() )
                        {
                            touching++;
                        }
                    }

                    if( screen->GetSheetPin( end ) )
                        touching++;

                    loose |= touching == 0;
                }

                // ... unless something joins it part way (a wire teed onto a segment's middle,
                // a pin or label on it): then the run carries a connection, only its tail is loose
                if( loose )
                {
                    for( SCH_ITEM* seg : run )
                    {
                        auto* l = static_cast<SCH_LINE*>( seg );
                        auto  inside = [&]( const VECTOR2I& p )
                        {
                            return p != l->GetStartPoint() && p != l->GetEndPoint() && l->HitTest( p, 0 );
                        };

                        for( SCH_ITEM* other : screen->Items().Overlapping( l->GetBoundingBox() ) )
                        {
                            if( run.count( other ) )
                                continue;

                            if( other->Type() == SCH_LINE_T )
                            {
                                auto* o = static_cast<SCH_LINE*>( other );
                                loose &= !( o->IsWire() && ( inside( o->GetStartPoint() ) || inside( o->GetEndPoint() ) ) );
                            }
                            else if( other->Type() == SCH_SYMBOL_T )
                            {
                                for( SCH_PIN* pin : static_cast<SCH_SYMBOL*>( other )->GetPins( nullptr ) )
                                    loose &= !inside( pin->GetPosition() );
                            }
                            else if( dynamic_cast<SCH_LABEL_BASE*>( other ) )
                            {
                                loose &= !inside( other->GetPosition() );
                            }
                        }

                        if( !loose )
                            break;
                    }
                }

                if( loose )
                {
                    removeWireRun( screen, line, nullptr, gone );
                    wires++;
                }
            }

            // labels on nothing (ERC's label_dangling: left by an edit by hand, or by a part
            // moved off its stub): no wire, pin, sheet pin or bus entry where they connect
            for( SCH_ITEM* item : screen->Items() )
            {
                auto* label = dynamic_cast<SCH_LABEL_BASE*>( item );

                if( !label || gone.count( item ) || item->Type() == SCH_DIRECTIVE_LABEL_T )
                    continue;

                const VECTOR2I at = label->GetPosition();
                bool           on = screen->GetPin( at, nullptr, true ) || screen->GetSheetPin( at );

                for( SCH_ITEM* other : screen->Items().Overlapping( at ) )
                {
                    if( on )
                        break;

                    if( other == item || gone.count( other ) )
                        continue;

                    if( other->Type() == SCH_LINE_T )
                        on = static_cast<SCH_LINE*>( other )->HitTest( at, 0 ) && !static_cast<SCH_LINE*>( other )->IsGraphicLine();
                    else if( other->Type() == SCH_BUS_WIRE_ENTRY_T || other->Type() == SCH_BUS_BUS_ENTRY_T )
                        on = other->HitTest( at, 0 );
                }

                if( !on )
                {
                    gone.insert( item );
                    labels++;
                }
            }
        }

        // islands (beta.23): a group of wires, labels and power symbols with no part's pin, sheet
        // pin or hierarchical label on it connects nothing to nothing (a power symbol left when
        // its pin was disconnected, with its stub and label). One with a global label is kept and
        // said: it may be waiting for its connection.
        if( aCtx.Request.dangling() )
        {
            std::vector<ISLAND> found;
            islands( *sheet, found );

            for( ISLAND& island : found )
            {
                if( !island.global.empty() )
                {
                    if( out.notes_size() < 12 )
                        out.add_notes( "kept, no part's pin on it but global label(s) " + island.global + ": " + island.what );

                    continue;
                }

                if( !island.drives.empty() )
                {
                    if( out.notes_size() < 12 )
                        out.add_notes( "kept, no part's pin on it but " + island.drives + " (a power output: it tells ERC "
                                       "the net is driven): " + island.what );

                    continue;
                }

                int added = 0;

                for( SCH_ITEM* m : island.members )
                {
                    if( gone.insert( m ).second )
                        added++;
                }

                if( !added )
                    continue;   // the loose-wire pass took it all already

                powers += island.powers;
                wires += island.wires;
                labels += island.labels;

                if( out.notes_size() < 12 )
                    out.add_notes( "connected to no part, " + island.what );
            }

            // junctions left with no wire of their own
            for( SCH_ITEM* item : screen->Items().OfType( SCH_JUNCTION_T ) )
            {
                bool held = false;

                for( SCH_ITEM* other : screen->Items().Overlapping( item->GetPosition() ) )
                {
                    if( other->Type() == SCH_LINE_T && !gone.count( other ) && static_cast<SCH_LINE*>( other )->IsWire()
                        && static_cast<SCH_LINE*>( other )->HitTest( item->GetPosition(), 0 ) )
                        held = true;
                }

                if( !held )
                    gone.insert( item );
            }
        }

        for( SCH_ITEM* item : gone )
            commit.Remove( item, screen );

        out.set_done( out.done() + wires + labels + powers );

        if( std::string shared = sharedNote( hierarchy, screen ); !shared.empty() && !gone.empty() )
            out.add_notes( "wires / labels deleted " + shared );
    }

    for( const std::string& ref : aCtx.Request.refs() )
    {
        auto symbols = findSymbols( ref );

        if( symbols.empty() )
        {
            // a sheet: its symbol on the parent (the stubs on its pins with it); what is on the
            // sheet goes with it, its file stays on disk
            auto sheets = findSheetSymbols( ref );

            if( sheets.size() == 1 )
            {
                auto& [sheet, parent] = sheets[0];

                for( SCH_SHEET_PIN* sp : sheet->GetPins() )
                {
                    PIN_AT at;
                    at.sheetPin = sp;
                    at.item = sp;
                    at.sheet = parent;
                    at.screen = parent.LastScreen();
                    at.pos = sp->GetPosition();
                    disconnectPin( at, commit );
                }

                commit.Remove( sheet, parent.LastScreen() );
                sheetsGone = true;
                sheetsN++;
                out.set_done( out.done() + 1 );

                // its parts (and its sub-sheets'), in this instance
                SCH_SHEET_PATH path = parent;
                path.push_back( sheet );
                int inside = 0;

                for( const SCH_SHEET_PATH& p : hierarchy )
                {
                    if( p != path && !p.IsContainedWithin( path ) )
                        continue;

                    for( SCH_ITEM* item : p.LastScreen()->Items().OfType( SCH_SYMBOL_T ) )
                        inside += static_cast<SCH_SYMBOL*>( item )->IsPower() ? 0 : 1;
                }

                const size_t n = instancesOf( hierarchy, sheet->GetScreen() ).size();
                out.add_notes( "sheet " + ref + ": its " + std::to_string( inside ) + " part(s) went with it"
                               + ( n > 1 ? "; " + str( wxFileName( sheet->GetScreen()->GetFileName() ).GetFullName() )
                                                   + " stays in the other " + std::to_string( n - 1 ) + " instance(s)"
                                         : "; its file stays on disk" ) );
            }
            else
            {
                out.add_errors( sheets.empty() ? "no part or sheet " + ref
                                               : "sheet name " + ref + " is used more than once; give its path" );
            }

            continue;
        }

        for( auto& [symbol, sheet] : symbols )
        {
            for( SCH_PIN* pin : symbol->GetPins( &sheet ) )
            {
                PIN_AT      at;
                std::string err;

                if( findPin( ref, str( pin->GetNumber() ), at, err ) )
                    disconnectPin( at, commit );
            }

            commit.Remove( symbol, sheet.LastScreen() );
        }

        // in a sheet file used more than once the part goes from every instance
        std::vector<SCH_SHEET_PATH> inst = instancesOf( hierarchy, symbols.front().second.LastScreen() );

        if( inst.size() > 1 )
        {
            std::string refs;

            for( const SCH_SHEET_PATH& p : inst )
                refs += ( refs.empty() ? "" : " " ) + str( symbols.front().first->GetRef( &p, false ) );

            if( out.notes_size() < 6 )
                out.add_notes( ref + ": " + sharedNote( hierarchy, symbols.front().second.LastScreen() ) + " (" + refs
                               + ")" );
        }

        partsN += (int) std::max<size_t>( inst.size(), 1 );
        out.set_done( out.done() + (int) std::max<size_t>( inst.size(), 1 ) );
    }

    if( out.done() )
    {
        int         parts = partsN;
        std::string what;

        for( const auto& [n, w] : { std::pair<int, const char*>{ sheetsN, " sheet(s)" }, { parts, " part(s)" }, { wires, " wire(s)" },
                                    { labels, " label(s) on nothing" }, { powers, " power symbol(s) on nothing" } } )
        {
            if( n )
                what += ( what.empty() ? "" : ", " ) + std::to_string( n ) + w;
        }

        if( aCtx.Request.dry_run() )
        {
            out.set_history_label( "would delete " + what + " (dry run: nothing changed)" );
            commit.Revert();
            return out;
        }

        out.set_history_label( "delete " + what );
        pushRecorded( commit, wx( out.history_label() ) );

        if( sheetsGone )
            hierarchyChanged();

        rebuildConnectivity();
        announce( wxS( "Agent: " ) + wx( out.history_label() ) );
    }
    else
    {
        commit.Revert();
    }

    return out;
}


void KICADD_HANDLER_SCH::addSheetPin( SCH_SHEET* aSheet, const wxString& aName, LABEL_FLAG_SHAPE aShape )
{
    // inputs on the left, everything else on the right, one every 2.54 mm from the top; the
    // sheet grows when its side is full
    SHEET_SIDE side = aShape == LABEL_FLAG_SHAPE::L_INPUT ? SHEET_SIDE::LEFT : SHEET_SIDE::RIGHT;
    int        n = 0;

    for( SCH_SHEET_PIN* sp : aSheet->GetPins() )
    {
        if( sp->GetSide() == side )
            n++;
    }

    const VECTOR2I pos = aSheet->GetPosition();
    VECTOR2I       size = aSheet->GetSize();
    int            y = pos.y + STUB * ( n + 1 );

    if( y > pos.y + size.y - STUB )
    {
        size.y = STUB * ( n + 2 );
        aSheet->Resize( size );
    }

    auto* pin = new SCH_SHEET_PIN( aSheet, VECTOR2I( side == SHEET_SIDE::LEFT ? pos.x : pos.x + size.x, y ), aName );
    pin->SetShape( aShape );
    pin->SetSide( side );
    pin->SetPosition( VECTOR2I( side == SHEET_SIDE::LEFT ? pos.x : pos.x + size.x, y ) );
    aSheet->AddPin( pin );
}


HANDLER_RESULT<SchSheetResponse> KICADD_HANDLER_SCH::handleAddSheet( const HANDLER_CONTEXT<SchAddSheet>& aCtx )
{
    if( !schematic() )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNHANDLED, "no schematic open" ) );

    if( auto err = busy() )
        return tl::unexpected( *err );

    const SchAddSheet& req = aCtx.Request;
    wxString           name = wx( req.name() );

    if( name.IsEmpty() || name.Contains( wxS( "/" ) ) )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "a sheet needs a name (no \"/\")" ) );

    std::string                   err;
    std::optional<SCH_SHEET_PATH> parent = findSheet( req.parent(), err );

    if( !parent )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, err ) );

    SCH_SCREEN* parentScreen = parent->LastScreen();

    for( SCH_ITEM* item : parentScreen->Items().OfType( SCH_SHEET_T ) )
    {
        if( static_cast<SCH_SHEET*>( item )->GetName() == name )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                              "sheet " + req.name() + " already exists there" ) );
    }

    // Its file: as asked or "<name>.kicad_sch", next to the root schematic. A new file, or one
    // that is a sheet of this schematic already: then another instance of it (its parts are
    // shared, each instance numbers them on its own).
    const wxString ext = wxS( "." ) + wxString( FILEEXT::KiCadSchematicFileExtension );
    wxString       file = req.file().empty() ? name + ext : wx( req.file() );
    file.Replace( wxS( " " ), wxS( "_" ) );

    if( !file.EndsWith( ext ) )
        file += ext;

    wxFileName root( schematic()->RootScreen()->GetFileName() );
    wxFileName abs( file );

    if( !abs.IsAbsolute() )
        abs.MakeAbsolute( root.GetPath() );

    SCH_SCREEN*    reused = nullptr;
    SCH_SHEET_LIST before = schematic()->Hierarchy();
    std::string    sheetFiles;

    for( SCH_SCREEN* s : screensOf( before ) )
    {
        if( s == schematic()->RootScreen() )
            continue;

        if( wxFileName( s->GetFileName() ) == abs )
            reused = s;

        sheetFiles += ( sheetFiles.empty() ? "" : ", " ) + str( wxFileName( s->GetFileName() ).GetFullName() );
    }

    if( wxFileName( schematic()->RootScreen()->GetFileName() ) == abs )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                          str( abs.GetFullName() ) + " is the root schematic; it can't be a sheet" ) );

    if( !reused && abs.FileExists() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                          str( abs.GetFullName() ) + " already exists and is no sheet of this schematic: "
                                                  "give another file name"
                                                  + ( sheetFiles.empty() ? std::string()
                                                                         : " (or one of its sheet files for another "
                                                                           "instance: " + sheetFiles + ")" ) ) );

    std::optional<SCH_SHEET_PATH> model;   // an instance there already: size, pins, sub-sheets

    if( reused )
    {
        for( size_t i = 0; i < parent->size(); ++i )
        {
            if( parent->at( i )->GetScreen() == reused )
                return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                                  str( abs.GetFullName() ) + " can't be put inside itself ("
                                                          + str( parent->PathHumanReadable() ) + ")" ) );
        }

        model = instancesOf( before, reused ).front();
    }

    VECTOR2I size( snap( iu( req.width() > 0 ? req.width() : 50.8 ) ), snap( iu( req.height() > 0 ? req.height() : 25.4 ) ) );

    if( model && req.width() <= 0 && req.height() <= 0 )
        size = model->Last()->GetSize();
    VECTOR2I pos;
    std::string note;

    if( req.has_x() && req.has_y() )
    {
        pos = VECTOR2I( snap( iu( req.x() ) ), snap( iu( req.y() ) ) );
    }
    else
    {
        // the first free spot on the parent, with room around for the pins' stubs and labels
        std::vector<BOX2I> taken;

        for( SCH_ITEM* item : parentScreen->Items() )
            taken.push_back( item->GetBoundingBox() );

        BOX2I body( VECTOR2I( 0, 0 ), size );
        body.Inflate( iu( 20.32 ), iu( 7.62 ) );

        const int left = iu( 25.4 ), top = iu( 25.4 );
        const int right = parentScreen->GetPageSettings().GetWidthIU( schIUScale.IU_PER_MILS ) - iu( 25.4 );
        const int bottom = parentScreen->GetPageSettings().GetHeightIU( schIUScale.IU_PER_MILS ) - iu( 40 );
        const int step = iu( 2.54 );
        bool      found = false;

        for( int y = top; y + body.GetHeight() < bottom && !found; y += step )
        {
            for( int x = left; x + body.GetWidth() < right && !found; x += step )
            {
                VECTOR2I anchor( snap( x - body.GetLeft() ), snap( y - body.GetTop() ) );
                BOX2I    box = body;
                box.Move( anchor );

                if( std::none_of( taken.begin(), taken.end(), [&]( const BOX2I& b ) { return b.Intersects( box ); } ) )
                {
                    pos = anchor;
                    found = true;
                }
            }
        }

        if( !found )
        {
            int lowest = top;

            for( const BOX2I& b : taken )
                lowest = std::max( lowest, b.GetBottom() );

            pos = VECTOR2I( snap( left + iu( 20.32 ) ), snap( lowest + iu( 10.16 ) ) );
            note = "the sheet is full: placed below it";
        }
    }

    // No parent item: SCH_COMMIT turns adding an item whose parent is a sheet into modifying
    // that sheet; the screen becomes its parent when it is appended.
    auto* sheet = new SCH_SHEET( nullptr, pos, size );
    sheet->GetField( FIELD_T::SHEET_NAME )->SetText( name );

    wxFileName rel( abs );
    rel.MakeRelativeTo( wxFileName( parentScreen->GetFileName() ).GetPath() );
    sheet->GetField( FIELD_T::SHEET_FILENAME )->SetText( rel.GetFullPath( wxPATH_UNIX ) );

    if( reused )
    {
        sheet->SetScreen( reused );

        // the model instance's sheet pins, at the same places on the frame
        const SCH_SHEET* other = model->Last();

        for( SCH_SHEET_PIN* op : other->GetPins() )
        {
            auto* pin = new SCH_SHEET_PIN( sheet, pos + ( op->GetPosition() - other->GetPosition() ), op->GetText() );
            pin->SetShape( op->GetShape() );
            pin->SetSide( op->GetSide() );
            pin->SetPosition( pos + ( op->GetPosition() - other->GetPosition() ) );
            sheet->AddPin( pin );
        }
    }
    else
    {
        auto* screen = new SCH_SCREEN( schematic() );
        screen->SetFileName( abs.GetFullPath() );
        screen->SetPageSettings( parentScreen->GetPageSettings() );
        screen->SetContentModified();
        sheet->SetScreen( screen );
    }

    SCH_SHEET_LIST hierarchy = schematic()->Hierarchy();
    SCH_SHEET_PATH instance = *parent;
    instance.push_back( sheet );
    instance.SetPageNumber( hierarchy.GetNextPageNumber() );

    sheet->AutoplaceFields( parentScreen, AUTOPLACE_AUTO );

    kicadd::KICADD_SCH_COMMIT commit( m_context->GetToolManager() );
    std::string               numbered;
    int                       parts = 0;

    if( reused )
    {
        // the new instance's paths (its file's sub-sheets too) and its parts' references there:
        // numbered as KiCad annotates a sheet, after every reference in use (one undo with the sheet)
        std::vector<SCH_SHEET_PATH> paths;

        for( const SCH_SHEET_PATH& p : before )
        {
            if( p != *model && !p.IsContainedWithin( *model ) )
                continue;

            SCH_SHEET_PATH np = instance;

            for( size_t i = model->size(); i < p.size(); ++i )
            {
                np.push_back( p.at( i ) );

                if( i + 1 == p.size() )
                    np.SetPageNumber( wxString::Format( wxS( "%d" ), (int) ( before.size() + paths.size() + 1 ) ) );
            }

            paths.push_back( np );
        }

        // Numbering looks every path up in the hierarchy (sheet numbers, shared suffixes): the
        // new instance must be in it, or the lookup comes back null. The sheet goes onto its
        // parent only while numbering; the commit below adds it for real (one undo).
        parentScreen->Append( sheet );
        schematic()->RefreshHierarchy();
        hierarchy = schematic()->Hierarchy();

        SCH_REFERENCE_LIST           references;
        SCH_MULTI_UNIT_REFERENCE_MAP locked;
        SCH_REFERENCE_LIST           powerRefs;
        before.GetSymbols( powerRefs, SYMBOL_FILTER_POWER );

        for( const SCH_SHEET_PATH& np : paths )
        {
            for( SCH_ITEM* item : np.LastScreen()->Items().OfType( SCH_SYMBOL_T ) )
            {
                auto* symbol = static_cast<SCH_SYMBOL*>( item );
                commit.Modify( symbol, np.LastScreen() );
                symbol->SetRef( &np, symbol->GetPrefix() + wxS( "?" ) );

                if( symbol->IsPower() )
                    AnnotateNewSymbol( symbol, { np }, powerRefs, schematic()->Settings(), &hierarchy );
                else
                    parts++;
            }

            np.GetSymbols( references, SYMBOL_FILTER_NON_POWER );
            np.GetMultiUnitSymbols( locked, SYMBOL_FILTER_NON_POWER );
        }

        if( references.GetCount() > 0 )
        {
            const SCHEMATIC_SETTINGS& set = schematic()->Settings();
            AnnotateReferences( references, std::move( locked ), *schematic(), ANNOTATE_CURRENT_SHEET,
                                (ANNOTATE_ORDER_T) set.m_AnnotateSortOrder, (ANNOTATE_ALGO_T) set.m_AnnotateMethod,
                                set.m_AnnotateStartNum, false, []( SCH_REFERENCE& ) {} );
        }

        parentScreen->Remove( sheet );
        schematic()->RefreshHierarchy();

        std::set<std::string> seen;

        for( size_t i = 0; i < references.GetCount(); ++i )
        {
            const std::string r = str( references[i].GetSymbol()->GetRef( &references[i].GetSheetPath(), false ) );

            if( seen.insert( r ).second && seen.size() <= 8 )
                numbered += ( numbered.empty() ? "" : " " ) + r;
        }

        if( seen.size() > 8 )
            numbered += " ... (" + std::to_string( seen.size() ) + " references)";
    }

    commit.Add( sheet, parentScreen );
    wxString what = wxS( "add sheet " ) + name;
    pushRecorded( commit, what );

    if( reused )
    {
        const size_t n = instancesOf( schematic()->Hierarchy(), reused ).size();
        note += std::string( note.empty() ? "" : "; " ) + "another instance of "
                + str( wxFileName( reused->GetFileName() ).GetFullName() ) + ", now " + std::to_string( n )
                + ": its " + std::to_string( parts ) + " part(s) are in each (values, footprints and wiring shared; "
                "references per instance), numbered here " + numbered + "; sheet pins as on "
                + str( model->PathHumanReadable() );
    }

    hierarchyChanged();
    rebuildConnectivity();
    announce( wxS( "Agent: " ) + what );

    SchSheetResponse out;
    packSheet( sheet, *parent, *out.mutable_sheet() );
    out.set_note( note );
    return out;
}


std::vector<std::string> KICADD_HANDLER_SCH::filesChangedOnDisk()
{
    // sheet files changed since KiCad last read or wrote them (edited outside: a script, a text
    // editor)
    std::set<wxString>       seen;
    std::vector<std::string> changed;

    for( const SCH_SHEET_PATH& sheet : schematic()->Hierarchy() )
    {
        const SCH_SCREEN* screen = sheet.LastScreen();

        if( !screen || screen->GetFileName().IsEmpty() || !seen.insert( screen->GetFileName() ).second )
            continue;

        if( kicadd::diskstamp::ChangedOnDisk( screen->GetFileName() ) )
            changed.push_back( str( wxFileName( screen->GetFileName() ).GetFullName() ) );
    }

    return changed;
}


std::optional<ApiResponseStatus> KICADD_HANDLER_SCH::changedOnDisk( bool aOverwrite )
{
    if( aOverwrite )
        return std::nullopt;

    // saving now would put the in-memory copy over those edits without a word
    std::string changed;

    for( const std::string& name : filesChangedOnDisk() )
        changed += ( changed.empty() ? "" : ", " ) + name;

    if( changed.empty() )
        return std::nullopt;

    return makeError( ApiStatusCode::AS_BAD_REQUEST,
                      "not saved: " + changed + " changed on disk since KiCad read it (edited outside?); "
                      "saving would overwrite that. project {reload: true} takes the disk's version (the "
                      "unsaved edits here are lost), sch_save {overwrite: true} keeps this one" );
}


HANDLER_RESULT<SchConnectResponse> KICADD_HANDLER_SCH::handleSave( const HANDLER_CONTEXT<SchSave>& aCtx )
{
    if( !schematic() )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNHANDLED, "no schematic open" ) );

    SchConnectResponse out;

    if( SCH_EDIT_FRAME* frame = editor() )
    {
        // In the Schematic Editor the file is the user's: sync_pcb reads the editor's schematic
        // and needs no save; an explicit save goes through the editor (title, modified flags).
        if( aCtx.Request.only_headless() )
        {
            out.set_history_label( "in the Schematic Editor: not saved (read from the editor)" );
            return out;
        }

        if( auto err = busy() )
            return tl::unexpected( *err );

        if( auto err = changedOnDisk( aCtx.Request.overwrite() ) )
            return tl::unexpected( *err );

        if( !frame->SaveProject() )
            return tl::unexpected( makeError( ApiStatusCode::AS_UNKNOWN, "saving the schematic failed" ) );

        announce( wxS( "Agent: saved the schematic" ) );
    }
    else if( auto err = changedOnDisk( aCtx.Request.overwrite() ) )
    {
        return tl::unexpected( *err );
    }
    else if( !m_context->SaveSchematic() )
    {
        return tl::unexpected( makeError( ApiStatusCode::AS_UNKNOWN, "saving the schematic failed" ) );
    }

    // the project is saved with it
    kicadd::diskstamp::Note( m_context->Prj().GetProjectFullName() );

    out.set_done( 1 );
    out.set_history_label( "saved " + str( m_context->GetCurrentFileName() ) );
    return out;
}


HANDLER_RESULT<SchNetlistText> KICADD_HANDLER_SCH::handleNetlistText( const HANDLER_CONTEXT<GetSchNetlistText>& aCtx )
{
    // the Schematic Editor: the board side asks it (MAIL_SCH_GET_NETLIST)
    if( !schematic() || editor() )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNHANDLED, "no headless schematic" ) );

    rebuildConnectivity();

    NETLIST_EXPORTER_KICAD exporter( schematic(), m_context->GetKiway() );
    STRING_FORMATTER       formatter;
    exporter.Format( &formatter, GNL_ALL | GNL_OPT_KICAD );

    SchNetlistText out;
    out.set_netlist( formatter.GetString() );
    return out;
}


// ---------------------------------------------------------------------------------------------
// Power symbols

const LIB_SYMBOL* KICADD_HANDLER_SCH::powerSymbol( const std::string& aNet, LIB_ID& aId )
{
    aId = LIB_ID( wxS( "power" ), wx( aNet ) );

    // the project's own power library first (a user who has one wants its symbols)
    try
    {
        SYMBOL_LIBRARY_ADAPTER* adapter = PROJECT_SCH::SymbolLibAdapter( &m_context->Prj() );

        if( adapter->HasLibrary( wxS( "power" ) ) )
        {
            adapter->LoadOne( wxS( "power" ) );

            if( LIB_SYMBOL* sym = adapter->LoadSymbol( aId ); sym && sym->IsPower() )
                return sym;
        }
    }
    catch( ... )
    {
    }

    // Else one of the project's own library "kicadd" (lib_create_symbol's): KiCad then finds what
    // the schematic uses. Under the name "power:GND" its ERC compared this drawing with the
    // official library's and warned for every power symbol (lib_symbol_mismatch).
    if( const LIB_SYMBOL* sym = projectPowerSymbol( aNet, aId ) )
        return sym;

    // (no such library possible: a read-only project, another library of that name)
    return madePowerSymbol( aNet, aNet );
}


const LIB_SYMBOL* KICADD_HANDLER_SCH::projectPowerSymbol( const std::string& aNet, LIB_ID& aId )
{
    const wxString projectDir = m_context->Prj().GetProjectPath();
    wxFileName     lib( projectDir, wxS( "kicadd.kicad_sym" ) );
    std::string    base = aNet;
    std::string    note;

    // what a symbol's name cannot hold ("A/B"); the net is in its Value
    for( char& c : base )
    {
        if( c == ':' || c == '/' || c == '\\' || c == '"' )
            c = '_';
    }

    try
    {
        SCH_IO_KICAD_SEXPR io;
        const bool         there = lib.FileExists();

        for( int k = 1; k < 10; ++k )
        {
            const std::string name = k == 1 ? base : base + "_" + std::to_string( k );
            const LIB_SYMBOL* have = there ? io.LoadSymbol( lib.GetFullPath(), wx( name ) ) : nullptr;

            // the name is a part's, or another net's
            if( have && ( !have->IsPower() || str( have->GetValueField().GetText() ) != aNet ) )
                continue;

            const LIB_SYMBOL* made = nullptr;

            if( !have )
            {
                made = madePowerSymbol( aNet, name );

                if( !made )
                    return nullptr;
            }

            // registered before it is written: nothing left behind where the name is taken
            const kicadd::LIBTABLE_RESULT table = kicadd::AddProjectLibrary(
                    projectDir, true, "kicadd", "${KIPRJMOD}/kicadd.kicad_sym", "symbols made by KiCadD", note );

            if( table != kicadd::LIBTABLE_RESULT::ADDED && table != kicadd::LIBTABLE_RESULT::PRESENT )
                return nullptr;

            if( made )
            {
                if( !there )
                    io.CreateLibrary( lib.GetFullPath() );

                auto copy = std::make_unique<LIB_SYMBOL>( *made );
                copy->SetLibId( LIB_ID( wxS( "kicadd" ), wx( name ) ) );
                io.SaveSymbol( lib.GetFullPath(), std::move( copy ) );
                have = io.LoadSymbol( lib.GetFullPath(), wx( name ) );
            }

            if( made || table == kicadd::LIBTABLE_RESULT::ADDED )
                kicadd::ReloadProjectLibrary( true, "kicadd" );

            if( !have )
                return nullptr;

            aId = LIB_ID( wxS( "kicadd" ), wx( name ) );
            std::unique_ptr<LIB_SYMBOL>& kept = m_powerSymbols["kicadd:" + aNet];
            kept = std::make_unique<LIB_SYMBOL>( *have );   // (io owns the one it loaded)
            kept->SetLibId( aId );
            return kept.get();
        }
    }
    catch( ... )
    {
    }

    return nullptr;
}


const LIB_SYMBOL* KICADD_HANDLER_SCH::madePowerSymbol( const std::string& aNet, const std::string& aName )
{
    auto it = m_powerSymbols.find( aName + "=" + aNet );

    if( it != m_powerSymbols.end() )
        return it->second.get();

    // Made here: a ground (triangle under the pin) or a supply (arrow over it). The pin is
    // hidden; its name is the net (a global power net, as in KiCad's power symbols).
    const bool        ground = groundName( aNet );
    const std::string q = sexprQuote( aNet );
    const std::string font = "(effects (font (size 1.27 1.27)))";
    const std::string hidden = "(effects (font (size 1.27 1.27)) (hide yes))";
    const std::string stroke = "(stroke (width 0) (type default)) (fill (type none))";

    std::string text;

    if( aNet == "PWR_FLAG" )
    {
        // KiCad's PWR_FLAG: tells ERC the net it touches is driven. Its pin is a power output,
        // so it names no net (a power input would: every net flagged would become one, PWR_FLAG).
        text = "(symbol " + sexprQuote( aName ) + " (power) (pin_numbers (hide yes)) (pin_names (offset 0) (hide yes)) "
               "(exclude_from_sim no) (in_bom yes) (on_board yes)\n"
               "  (property \"Reference\" \"#FLG\" (at 0 1.905 0) " + hidden + ")\n"
               "  (property \"Value\" \"PWR_FLAG\" (at 0 3.81 0) " + font + ")\n"
               "  (property \"Footprint\" \"\" (at 0 0 0) " + hidden + ")\n"
               "  (property \"Datasheet\" \"~\" (at 0 0 0) " + hidden + ")\n"
               "  (property \"Description\" \"Special symbol for telling ERC where power comes from\" (at 0 0 0) " + hidden + ")\n"
               "  (symbol " + sexprQuote( aName + "_0_0" ) + "\n"
               "    (pin power_out line (at 0 0 90) (length 0) (name \"pwr\" " + font + ") (number \"1\" " + font + "))\n"
               "  )\n"
               "  (symbol " + sexprQuote( aName + "_0_1" ) + "\n"
               "    (polyline (pts (xy 0 0) (xy 0 1.27) (xy -1.016 1.905) (xy 0 2.54) (xy 1.016 1.905) (xy 0 1.27)) " + stroke + ")\n"
               "  )\n)\n";
    }
    else
    {
        text = "(symbol " + sexprQuote( aName ) + " (power) (pin_names (offset 0)) (exclude_from_sim no) (in_bom yes) (on_board yes)\n";
        text += std::string( "  (property \"Reference\" \"#PWR\" (at 0 " ) + ( ground ? "-6.35" : "-3.81" ) + " 0) " + hidden + ")\n";
        text += "  (property \"Value\" " + q + " (at 0 " + ( ground ? "-3.81" : "3.556" ) + " 0) " + font + ")\n";
        text += "  (property \"Footprint\" \"\" (at 0 0 0) " + hidden + ")\n";
        text += "  (property \"Datasheet\" \"\" (at 0 0 0) " + hidden + ")\n";
        text += "  (property \"Description\" " + sexprQuote( "Power symbol for net " + aNet + " (KiCadD)" ) + " (at 0 0 0) " + hidden + ")\n";
        text += "  (symbol " + sexprQuote( aName + "_0_1" ) + "\n";

        if( ground )
            text += "    (polyline (pts (xy 0 0) (xy 0 -1.27) (xy 1.27 -1.27) (xy 0 -2.54) (xy -1.27 -1.27) (xy 0 -1.27)) " + stroke + ")\n";
        else
            text += "    (polyline (pts (xy -0.762 1.27) (xy 0 2.54) (xy 0.762 1.27)) " + stroke + ")\n"
                    "    (polyline (pts (xy 0 0) (xy 0 2.54)) " + stroke + ")\n";

        text += "  )\n";
        text += "  (symbol " + sexprQuote( aName + "_1_1" ) + "\n";
        text += std::string( "    (pin power_in line (at 0 0 " ) + ( ground ? "270" : "90" ) + ") (length 0) (hide yes) (name " + q
                + " " + font + ") (number \"1\" " + font + "))\n";
        text += "  )\n)\n";
    }

    std::vector<LIB_SYMBOL*> parsed;

    try
    {
        parsed = SCH_IO_KICAD_SEXPR::ParseLibSymbols( text, "KiCadD power symbol" );
    }
    catch( ... )
    {
    }

    if( parsed.empty() )
        return nullptr;

    for( size_t i = 1; i < parsed.size(); ++i )
        delete parsed[i];

    parsed[0]->SetLibId( LIB_ID( wxS( "power" ), wx( aName ) ) );
    m_powerSymbols[aName + "=" + aNet].reset( parsed[0] );
    return parsed[0];
}


SCH_SYMBOL* KICADD_HANDLER_SCH::newPowerSymbol( const std::string& aNet, const VECTOR2I& aPos, const VECTOR2I& aOut,
                                                const SCH_SHEET_PATH& aSheet, SCH_REFERENCE_LIST& aPowerRefs )
{
    LIB_ID            id;
    const LIB_SYMBOL* lib = powerSymbol( aNet, id );

    if( !lib )
        return nullptr;

    SCH_SHEET_PATH sheet = aSheet;
    auto*          symbol = new SCH_SYMBOL( *lib, id, &sheet, 1, 0, aPos );

    // A ground hangs down, a supply points up: turned over only when the wire comes from that
    // side (a pin at the bottom of a part gets its ground below it, unturned).
    const bool ground = groundName( aNet );

    if( ( ground && aOut.y < 0 ) || ( !ground && aOut.y > 0 ) )
        symbol->SetOrientationProp( SYMBOL_ANGLE_180 );

    // the pin is at the symbol's origin: put it on aPos whatever the rotation
    if( !symbol->GetPins( &sheet ).empty() )
        symbol->Move( aPos - symbol->GetPins( &sheet )[0]->GetPosition() );

    // on a sheet file used more than once: a number in each instance
    SCH_SHEET_LIST              hierarchy = schematic()->Hierarchy();
    std::vector<SCH_SHEET_PATH> paths = instancesOf( hierarchy, sheet.LastScreen() );
    std::erase_if( paths, [&]( const SCH_SHEET_PATH& p ) { return p == sheet; } );
    paths.insert( paths.begin(), sheet );

    for( const SCH_SHEET_PATH& p : paths )
        symbol->SetRef( &p, wxS( "#PWR?" ) );

    AnnotateNewSymbol( symbol, paths, aPowerRefs, schematic()->Settings(), &hierarchy );
    symbol->AutoplaceFields( sheet.LastScreen(), AUTOPLACE_AUTO );
    return symbol;
}


// ---------------------------------------------------------------------------------------------
// Move / rotate a part

HANDLER_RESULT<SchTitleBlockResponse> KICADD_HANDLER_SCH::handleTitleBlock( const HANDLER_CONTEXT<SchTitleBlock>& aCtx )
{
    if( !schematic() )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNHANDLED, "no schematic open" ) );

    const SchTitleBlock& req = aCtx.Request;
    const bool           change = req.has_title() || req.has_revision() || req.has_date() || req.has_company()
                                || !req.comments().empty();

    for( const auto& [idx, text] : req.comments() )
    {
        if( idx < 1 || idx > 9 )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "comments are numbered 1 to 9" ) );
    }

    // the sheet to show (and change, unless all_sheets)
    SCH_SHEET_PATH shown = schematic()->Hierarchy().front();

    if( !req.sheet().empty() )
    {
        std::string                   err;
        std::optional<SCH_SHEET_PATH> asked = findSheet( req.sheet(), err );

        if( !asked )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, err ) );

        shown = *asked;
    }

    SchTitleBlockResponse out;

    if( change )
    {
        if( auto err = busy() )
            return tl::unexpected( *err );

        std::set<SCH_SCREEN*> screens;

        if( req.all_sheets() )
        {
            for( const SCH_SHEET_PATH& path : schematic()->Hierarchy() )
                screens.insert( path.LastScreen() );
        }
        else
        {
            screens.insert( shown.LastScreen() );
        }

        for( SCH_SCREEN* screen : screens )
        {
            TITLE_BLOCK tb = screen->GetTitleBlock();

            if( req.has_title() )    tb.SetTitle( wx( req.title() ) );
            if( req.has_revision() ) tb.SetRevision( wx( req.revision() ) );
            if( req.has_date() )     tb.SetDate( wx( req.date() ) );
            if( req.has_company() )  tb.SetCompany( wx( req.company() ) );

            for( const auto& [idx, text] : req.comments() )
                tb.SetComment( idx - 1, wx( text ) );

            screen->SetTitleBlock( tb );
            screen->SetContentModified();
        }

        // a title block is the file's: every sheet showing that file has it
        int pages = 0;

        for( const SCH_SHEET_PATH& path : schematic()->Hierarchy() )
            pages += screens.count( path.LastScreen() ) ? 1 : 0;

        out.set_changed( pages );

        if( !req.all_sheets() )
        {
            if( std::string shared = sharedNote( schematic()->Hierarchy(), shown.LastScreen() ); !shared.empty() )
                out.set_note( "set " + shared + " (a title block belongs to the file)" );
        }

        // the editor: the frame redrawn, the title marked modified
        if( SCH_EDIT_FRAME* frame = editor() )
        {
            frame->OnModify();
            frame->HardRedraw();
        }

        announce( wxS( "Agent: title block" ) );
    }

    const TITLE_BLOCK& tb = shown.LastScreen()->GetTitleBlock();
    out.set_title( str( tb.GetTitle() ) );
    out.set_revision( str( tb.GetRevision() ) );
    out.set_date( str( tb.GetDate() ) );
    out.set_company( str( tb.GetCompany() ) );

    for( int i = 0; i < 9; ++i )
    {
        if( !tb.GetComment( i ).IsEmpty() )
            ( *out.mutable_comments() )[i + 1] = str( tb.GetComment( i ) );
    }

    out.set_sheet( str( shown.PathHumanReadable() ) );
    return out;
}


HANDLER_RESULT<SchPartResponse> KICADD_HANDLER_SCH::moveSheet( const SchMove& aReq )
{
    auto sheets = findSheetSymbols( aReq.ref() );

    if( sheets.size() != 1 )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                          std::to_string( sheets.size() ) + " sheets are called " + aReq.ref()
                                                  + ": give its path (sch_summary lists them)" ) );

    if( aReq.has_rotation() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "a sheet is not rotated: x/y or dx/dy" ) );

    const bool absolute = aReq.has_x() || aReq.has_y();

    if( absolute && !( aReq.has_x() && aReq.has_y() ) )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "give both x and y (or dx / dy)" ) );

    auto [sheet, parent] = sheets.front();
    SCH_SCREEN*    screen = parent.LastScreen();
    const VECTOR2I delta = absolute ? VECTOR2I( snap( iu( aReq.x() ) ), snap( iu( aReq.y() ) ) ) - sheet->GetPosition()
                                    : VECTOR2I( snap( iu( aReq.dx() ) ), snap( iu( aReq.dy() ) ) );

    if( delta == VECTOR2I( 0, 0 ) )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, aReq.ref() + " is there already" ) );

    rebuildConnectivity();
    std::map<std::string, std::string>       twin;
    const std::map<std::string, std::string> netsBefore = pinNets( &twin );

    kicadd::KICADD_SCH_COMMIT commit( m_context->GetToolManager() );
    std::set<SCH_ITEM*>       moved;
    std::vector<std::string>  draggedLines;

    // what sits on each sheet pin goes with it: labels and no-connect flags move, wires are
    // dragged (straight on, or an L where the wire would run askew)
    for( SCH_SHEET_PIN* pin : sheet->GetPins() )
    {
        const VECTOR2I at = pin->GetPosition();
        const VECTOR2I to = at + delta;
        std::vector<SCH_ITEM*> onPin;

        for( SCH_LABEL_BASE* label : labelsAt( screen, at ) )
            onPin.push_back( label );

        if( SCH_NO_CONNECT* nc = noConnectAt( screen, at ) )
            onPin.push_back( nc );

        for( SCH_ITEM* item : onPin )
        {
            if( moved.insert( item ).second )
            {
                commit.Modify( item, screen );
                item->Move( delta );
            }
        }

        for( SCH_LINE* wire : wiresEndingAt( screen, at ) )
        {
            if( !moved.insert( wire ).second )
                continue;

            const bool     startHere = wire->GetStartPoint() == at;
            const VECTOR2I wireEnd = startHere ? wire->GetEndPoint() : wire->GetStartPoint();
            std::string    line = aReq.ref() + "." + str( pin->GetText() ) + " wire to " + mmPt( wireEnd );

            if( wireEnd == to )
            {
                commit.Remove( wire, screen );
                draggedLines.push_back( line + ": now zero length, removed" );
                continue;
            }

            commit.Modify( wire, screen );

            if( wireEnd.x == to.x || wireEnd.y == to.y )
            {
                ( startHere ? wire->SetStartPoint( to ) : wire->SetEndPoint( to ) );
                draggedLines.push_back( line + ": still straight" );
                continue;
            }

            // out of the pin the way the wire left it, then over to the far end
            const bool     horizontal = at.y == wireEnd.y;
            const VECTOR2I corner = horizontal ? VECTOR2I( wireEnd.x, to.y ) : VECTOR2I( to.x, wireEnd.y );
            wire->SetStartPoint( to );
            wire->SetEndPoint( corner );

            auto* rest = new SCH_LINE( corner, LAYER_WIRE );
            rest->SetEndPoint( wireEnd );
            commit.Add( rest, screen );
            draggedLines.push_back( line + ": an L through " + mmPt( corner ) );
        }
    }

    commit.Modify( sheet, screen );
    sheet->Move( delta );

    wxString                      what = wxS( "move sheet " ) + wx( aReq.ref() );
    std::vector<kicadd::SCH_EDIT> redo = std::move( m_redo );
    m_redo.clear();
    const bool recorded = pushRecorded( commit, what );
    rebuildConnectivity();

    if( !recorded )
        m_redo = std::move( redo );

    const std::vector<std::string> rewired = netChanges( netsBefore, pinNets(), false, &twin );

    if( !rewired.empty() && !aReq.allow_rewire() )
    {
        if( recorded )
            dropLastEdit( std::move( redo ) );

        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                          "move refused (nothing changed): it would change "
                                                  + std::to_string( rewired.size() ) + " pin net(s): "
                                                  + listChanges( rewired )
                                                  + ". Pick another spot, or allow_rewire=true to do it anyway" ) );
    }

    const BOX2I box = sheet->GetBodyBoundingBox();
    std::string note = "sheet " + aReq.ref() + " @" + mmPt( sheet->GetPosition() ) + " (to " + mmPt( box.GetEnd() ) + ")";

    if( !draggedLines.empty() )
    {
        note += "; " + std::to_string( draggedLines.size() ) + " wire(s) dragged along:";

        for( size_t i = 0; i < draggedLines.size() && i < 12; ++i )
            note += "\n    " + draggedLines[i];

        if( draggedLines.size() > 12 )
            note += "\n    (+" + std::to_string( draggedLines.size() - 12 ) + " more)";
    }

    if( !rewired.empty() )
        note += "; rewired " + std::to_string( rewired.size() ) + " pin net(s): " + listChanges( rewired );

    // overlaps: a warning (the agent may be shuffling things around)
    for( SCH_ITEM* item : screen->Items().Overlapping( box ) )
    {
        if( item == sheet )
            continue;

        if( item->Type() == SCH_SHEET_T && static_cast<SCH_SHEET*>( item )->GetBodyBoundingBox().Intersects( box ) )
            note += "; overlaps sheet " + str( static_cast<SCH_SHEET*>( item )->GetName() );
        else if( item->Type() == SCH_SYMBOL_T && !static_cast<SCH_SYMBOL*>( item )->IsPower()
                 && static_cast<SCH_SYMBOL*>( item )->GetBodyBoundingBox().Intersects( box ) )
            note += "; overlaps " + str( static_cast<SCH_SYMBOL*>( item )->GetRef( &parent ) );
    }

    announce( wxS( "Agent: " ) + what );

    if( std::string shared = sharedNote( schematic()->Hierarchy(), screen ); !shared.empty() )
        note += "; moved " + shared;

    SchPartResponse out;   // no symbol: the note says it
    out.set_note( note );
    return out;
}


HANDLER_RESULT<SchPartResponse> KICADD_HANDLER_SCH::handleMove( const HANDLER_CONTEXT<SchMove>& aCtx )
{
    if( !schematic() )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNHANDLED, "no schematic open" ) );

    if( auto err = busy() )
        return tl::unexpected( *err );

    const SchMove& req = aCtx.Request;
    auto           symbols = findSymbols( req.ref() );

    if( symbols.empty() && !findSheetSymbols( req.ref() ).empty() )
        return moveSheet( req );

    if( symbols.empty() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "no part or sheet " + req.ref() ) );

    std::vector<std::pair<SCH_SYMBOL*, SCH_SHEET_PATH>> targets;

    for( auto& entry : symbols )
    {
        if( req.unit() <= 0 || entry.first->GetUnit() == req.unit() )
            targets.push_back( entry );
    }

    if( targets.empty() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                          req.ref() + " has no unit " + std::to_string( req.unit() ) + " placed" ) );

    const bool absolute = req.has_x() || req.has_y();

    if( absolute && !( req.has_x() && req.has_y() ) )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "give both x and y (or dx / dy)" ) );

    if( absolute && targets.size() > 1 )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                          req.ref() + " has " + std::to_string( targets.size() )
                                                  + " units placed: give unit with x / y (dx / dy moves them all)" ) );

    std::optional<SYMBOL_ORIENTATION_PROP> orient;

    if( req.has_rotation() )
    {
        switch( ( ( req.rotation() % 360 ) + 360 ) % 360 )
        {
        case 0:   orient = SYMBOL_ANGLE_0;   break;
        case 90:  orient = SYMBOL_ANGLE_90;  break;
        case 180: orient = SYMBOL_ANGLE_180; break;
        case 270: orient = SYMBOL_ANGLE_270; break;
        default:
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "rotation is 0, 90, 180 or 270" ) );
        }
    }

    rebuildConnectivity();

    // KiCad connects by coordinates: a pin, stub end or label put down on someone else's wire or
    // label joins that net without a word. Compared after the move.
    std::map<std::string, std::string>       twin;
    const std::map<std::string, std::string> netsBefore = pinNets( &twin );

    kicadd::KICADD_SCH_COMMIT commit( m_context->GetToolManager() );
    std::string              note;
    int                      dragged = 0;
    std::vector<std::string> draggedLines;

    for( auto& [symbol, sheet] : targets )
    {
        SCH_SCREEN* screen = sheet.LastScreen();

        // What hangs on each pin, taken off now and put back at the pin's new place
        struct STUB_AT
        {
            int                                          length = STUB;
            std::vector<std::unique_ptr<SCH_LABEL_BASE>> labels;
            std::vector<SCH_SYMBOL*>                     power;     // moved, not re-made
        };

        struct ATTACHED
        {
            SCH_PIN*                                     pin = nullptr;
            bool                                         noConnect = false;
            std::vector<std::unique_ptr<SCH_LABEL_BASE>> labels;    // right on the pin
            std::vector<STUB_AT>                         stubs;
            std::vector<std::pair<SCH_LINE*, bool>>      drag;      // wire, its start is on the pin
        };

        std::set<SCH_ITEM*>   gone;
        std::vector<ATTACHED> attached;
        std::set<VECTOR2I>    seen;     // stacked pins: once per point

        auto take = [&]( SCH_ITEM* aItem )
        {
            if( gone.insert( aItem ).second )
                commit.Remove( aItem, screen );
        };

        for( SCH_PIN* pin : symbol->GetPins( &sheet ) )
        {
            const VECTOR2I at = pin->GetPosition();

            if( !seen.insert( at ).second )
                continue;

            ATTACHED a;
            a.pin = pin;

            if( SCH_NO_CONNECT* nc = noConnectAt( screen, at ) )
            {
                a.noConnect = true;
                take( nc );
            }

            for( SCH_LABEL_BASE* label : labelsAt( screen, at ) )
            {
                a.labels.emplace_back( static_cast<SCH_LABEL_BASE*>( label->Clone() ) );
                take( label );
            }

            for( SCH_LINE* wire : wiresEndingAt( screen, at ) )
            {
                const bool     startHere = wire->GetStartPoint() == at;
                const VECTOR2I farEnd = startHere ? wire->GetEndPoint() : wire->GetStartPoint();

                // a stub: straight out, and at its far end only its label / power symbol
                std::vector<SCH_LABEL_BASE*> farLabels = labelsAt( screen, farEnd );
                std::vector<SCH_SYMBOL*>     farPower = powerSymbolsAt( screen, farEnd );
                bool                         farPin = false;

                for( SCH_ITEM* item : screen->Items().Overlapping( SCH_SYMBOL_T, farEnd ) )
                {
                    auto* other = static_cast<SCH_SYMBOL*>( item );

                    if( !other->IsPower() )
                    {
                        for( SCH_PIN* p : other->GetPins( nullptr ) )
                            farPin |= p->GetPosition() == farEnd;
                    }
                }

                const bool stub = wiresEndingAt( screen, farEnd ).size() == 1 && !farPin
                                  && ( !farLabels.empty() || !farPower.empty() )
                                  && ( farEnd.x == at.x || farEnd.y == at.y );

                if( !stub )
                {
                    a.drag.emplace_back( wire, startHere );
                    continue;
                }

                STUB_AT s;
                s.length = std::max( std::abs( farEnd.x - at.x ), std::abs( farEnd.y - at.y ) );

                for( SCH_LABEL_BASE* label : farLabels )
                {
                    s.labels.emplace_back( static_cast<SCH_LABEL_BASE*>( label->Clone() ) );
                    take( label );
                }

                s.power = farPower;
                take( wire );
                a.stubs.push_back( std::move( s ) );
            }

            attached.push_back( std::move( a ) );
        }

        // the part itself
        commit.Modify( symbol, screen );

        if( orient )
            symbol->SetOrientationProp( *orient );

        if( absolute )
            symbol->SetPosition( VECTOR2I( snap( iu( req.x() ) ), snap( iu( req.y() ) ) ) );
        else
            symbol->Move( VECTOR2I( snap( iu( req.dx() ) ), snap( iu( req.dy() ) ) ) );

        if( orient )
            symbol->AutoplaceFields( screen, AUTOPLACE_AUTO );

        // Something already at a spot (not what this move takes away)
        auto taken = [&]( const VECTOR2I& aPos )
        {
            for( SCH_LABEL_BASE* l : labelsAt( screen, aPos ) )
                if( !gone.count( l ) )
                    return true;

            for( SCH_LINE* w : wiresEndingAt( screen, aPos ) )
                if( !gone.count( w ) )
                    return true;

            if( SCH_NO_CONNECT* nc = noConnectAt( screen, aPos ); nc && !gone.count( nc ) )
                return true;

            return false;
        };

        for( ATTACHED& a : attached )
        {
            const VECTOR2I at = a.pin->GetPosition();
            const VECTOR2I out = pinOut( a.pin, symbol );

            if( a.noConnect )
                commit.Add( new SCH_NO_CONNECT( at ), screen );

            for( std::unique_ptr<SCH_LABEL_BASE>& label : a.labels )
            {
                label->SetPosition( at );
                spinAway( label.get(), out );
                commit.Add( label.release(), screen );
            }

            for( STUB_AT& s : a.stubs )
            {
                VECTOR2I end = at + out * s.length;

                for( int k = 1; k <= 4 && taken( end ); ++k )
                    end = at + out * ( s.length + STUB * k );

                auto* wire = new SCH_LINE( at, LAYER_WIRE );
                wire->SetEndPoint( end );
                commit.Add( wire, screen );

                for( std::unique_ptr<SCH_LABEL_BASE>& label : s.labels )
                {
                    label->SetPosition( end );
                    spinAway( label.get(), out );
                    commit.Add( label.release(), screen );
                }

                for( SCH_SYMBOL* power : s.power )
                {
                    commit.Modify( power, screen );
                    const bool ground = power->GetPins( nullptr ).empty()
                                                ? false
                                                : groundName( str( power->GetPins( nullptr )[0]->GetName() ) );
                    power->SetOrientationProp( ( ground && out.y < 0 ) || ( !ground && out.y > 0 ) ? SYMBOL_ANGLE_180
                                                                                                    : SYMBOL_ANGLE_0 );

                    if( !power->GetPins( nullptr ).empty() )
                        power->Move( end - power->GetPins( nullptr )[0]->GetPosition() );

                    power->AutoplaceFields( screen, AUTOPLACE_AUTO );
                }
            }

            // A longer wire: its end goes with the pin. Straight still: as is; on the spot: gone;
            // askew: an L, out of the pin first (unless that corner is someone else's spot)
            for( auto& [wire, startHere] : a.drag )
            {
                const VECTOR2I wireEnd = startHere ? wire->GetEndPoint() : wire->GetStartPoint();
                std::string    line = str( symbol->GetRef( &sheet ) ) + "." + str( a.pin->GetNumber() ) + " wire to "
                                   + mmPt( wireEnd );
                dragged++;

                if( wireEnd == at )
                {
                    take( wire );
                    draggedLines.push_back( line + ": now zero length, removed" );
                    continue;
                }

                commit.Modify( wire, screen );

                if( wireEnd.x == at.x || wireEnd.y == at.y )
                {
                    if( startHere )
                        wire->SetStartPoint( at );
                    else
                        wire->SetEndPoint( at );

                    draggedLines.push_back( line + ": still straight" );
                    continue;
                }

                // the wire keeps its direction into its wireEnd end (so it does not fold back over
                // what continues there); a new leg from the pin meets it, unless that corner is
                // someone else's spot
                const VECTOR2I was = startHere ? wire->GetStartPoint() : wire->GetEndPoint();
                const bool     vertical = was.x == wireEnd.x;
                const VECTOR2I keep = vertical ? VECTOR2I( wireEnd.x, at.y ) : VECTOR2I( at.x, wireEnd.y );
                const VECTOR2I other = vertical ? VECTOR2I( at.x, wireEnd.y ) : VECTOR2I( wireEnd.x, at.y );
                const VECTOR2I corner = taken( keep ) && !taken( other ) ? other : keep;

                wire->SetStartPoint( at );
                wire->SetEndPoint( corner );

                auto* rest = new SCH_LINE( corner, LAYER_WIRE );
                rest->SetEndPoint( wireEnd );
                commit.Add( rest, screen );
                draggedLines.push_back( line + ": an L through " + mmPt( corner ) );
            }
        }

        // a warning, not a refusal: the agent may be shuffling parts around
        BOX2I body = symbol->GetBodyBoundingBox();

        for( SCH_ITEM* item : screen->Items().Overlapping( SCH_SYMBOL_T, body ) )
        {
            auto* other = static_cast<SCH_SYMBOL*>( item );

            if( other != symbol && !other->IsPower() && other->GetBodyBoundingBox().Intersects( body ) )
            {
                note += std::string( note.empty() ? "" : "; " ) + "overlaps " + str( other->GetRef( &sheet ) );
            }
        }
    }

    if( dragged )
    {
        note += std::string( note.empty() ? "" : "; " ) + std::to_string( dragged ) + " wire(s) dragged along:";

        for( size_t i = 0; i < draggedLines.size() && i < 12; ++i )
            note += "\n    " + draggedLines[i];

        if( draggedLines.size() > 12 )
            note += "\n    (+" + std::to_string( draggedLines.size() - 12 ) + " more)";
    }

    wxString                      what = wxS( "move " ) + wx( req.ref() );
    std::vector<kicadd::SCH_EDIT> redo = std::move( m_redo );
    m_redo.clear();
    const bool recorded = pushRecorded( commit, what );
    rebuildConnectivity();

    if( !recorded )
        m_redo = std::move( redo );

    const std::vector<std::string> rewired = netChanges( netsBefore, pinNets(), false, &twin );

    if( !rewired.empty() && !req.allow_rewire() )
    {
        if( recorded )
            dropLastEdit( std::move( redo ) );

        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                          "move refused (nothing changed): it would change "
                                                  + std::to_string( rewired.size() ) + " pin net(s): "
                                                  + listChanges( rewired )
                                                  + ". Pick another spot, or allow_rewire=true to do it anyway" ) );
    }

    if( !rewired.empty() )
        note += std::string( note.empty() ? "" : "; " ) + "rewired " + std::to_string( rewired.size() )
                + " pin net(s): " + listChanges( rewired );

    announce( wxS( "Agent: " ) + what );

    SchPartResponse out;
    packSymbol( targets[0].first, targets[0].second, true, *out.mutable_symbol() );

    for( size_t i = 1; i < targets.size(); ++i )
    {
        SchSymbol unit;
        packSymbol( targets[i].first, targets[i].second, true, unit );

        for( const SchPin& p : unit.pins() )
            *out.mutable_symbol()->add_pins() = p;
    }

    if( std::string shared = sharedNote( schematic()->Hierarchy(), targets[0].second.LastScreen() ); !shared.empty() )
        note += std::string( note.empty() ? "" : "; " ) + "moved " + shared;

    out.set_note( note );
    return out;
}


// ---------------------------------------------------------------------------------------------
// Wires

HANDLER_RESULT<SchWireResponse> KICADD_HANDLER_SCH::handleWire( const HANDLER_CONTEXT<SchWire>& aCtx )
{
    if( !schematic() )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNHANDLED, "no schematic open" ) );

    if( auto err = busy() )
        return tl::unexpected( *err );

    const SchWire& req = aCtx.Request;

    if( req.points_size() < 2 )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "a wire needs two or more points" ) );

    std::string                   sheetErr;
    std::optional<SCH_SHEET_PATH> sheet = findSheet( req.sheet(), sheetErr );

    if( !sheet )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, sheetErr ) );

    SCH_SCREEN*           screen = sheet->LastScreen();
    std::vector<VECTOR2I> pts;

    for( const SchPoint& p : req.points() )
    {
        VECTOR2I v( snap( iu( p.x() ) ), snap( iu( p.y() ) ) );

        if( pts.empty() || pts.back() != v )
            pts.push_back( v );
    }

    if( pts.size() < 2 )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "the points are all the same (on the 1.27 mm grid)" ) );

    rebuildConnectivity();
    std::map<std::string, std::string>       twin;
    const std::map<std::string, std::string> netsBefore = pinNets( &twin );

    // Where existing things connect: a new segment running over one of these points is split
    // there, so it connects (KiCad connects wire ends, not wire middles).
    std::vector<VECTOR2I> connections = screen->GetConnections();

    for( SCH_ITEM* item : screen->Items().OfType( SCH_LINE_T ) )
    {
        auto* line = static_cast<SCH_LINE*>( item );

        if( line->IsWire() )
        {
            connections.push_back( line->GetStartPoint() );
            connections.push_back( line->GetEndPoint() );
        }
    }

    std::vector<SCH_ITEM*> wires;
    kicadd::KICADD_SCH_COMMIT commit( m_context->GetToolManager() );
    std::string            note;
    bool                   diagonal = false;

    for( size_t i = 0; i + 1 < pts.size(); ++i )
    {
        const VECTOR2I a = pts[i], b = pts[i + 1];
        diagonal |= a.x != b.x && a.y != b.y;

        // the points of others on this segment, in order from a
        SEG                   seg( a, b );
        std::vector<VECTOR2I> cuts;

        for( const VECTOR2I& c : connections )
        {
            if( c != a && c != b && seg.Contains( c ) )
                cuts.push_back( c );
        }

        std::sort( cuts.begin(), cuts.end(),
                   [&]( const VECTOR2I& p, const VECTOR2I& q )
                   { return ( p - a ).SquaredEuclideanNorm() < ( q - a ).SquaredEuclideanNorm(); } );
        cuts.erase( std::unique( cuts.begin(), cuts.end() ), cuts.end() );

        VECTOR2I from = a;
        cuts.push_back( b );

        for( const VECTOR2I& to : cuts )
        {
            auto* wire = new SCH_LINE( from, LAYER_WIRE );
            wire->SetEndPoint( to );
            wires.push_back( wire );
            from = to;
        }
    }

    if( diagonal )
        note = "some segments are diagonal (give a corner point for right angles)";

    // Junction dots where three or more meet; an existing wire passing through one is split
    std::vector<SCH_JUNCTION*> junctions = JUNCTION_HELPERS::PreviewJunctions( screen, wires );

    for( SCH_ITEM* wire : wires )
        commit.Add( wire, screen );

    for( SCH_JUNCTION* j : junctions )
    {
        const VECTOR2I at = j->GetPosition();

        for( SCH_LINE* old : screen->GetBusesAndWires( at, true ) )
        {
            if( !old->IsWire() )
                continue;

            commit.Modify( old, screen );
            SCH_LINE* rest = old->BreakAt( &commit, at );
            commit.Add( rest, screen );
        }

        commit.Add( j, screen );
    }

    // an existing wire end landing on the middle of an existing wire is not our business; the
    // new wire's own ends landing on old wire middles are (a T joint)
    for( const VECTOR2I& end : { pts.front(), pts.back() } )
    {
        if( std::any_of( junctions.begin(), junctions.end(), [&]( SCH_JUNCTION* j ) { return j->GetPosition() == end; } ) )
            continue;

        for( SCH_LINE* old : screen->GetBusesAndWires( end, true ) )
        {
            if( !old->IsWire() )
                continue;

            commit.Modify( old, screen );
            SCH_LINE* rest = old->BreakAt( &commit, end );
            commit.Add( rest, screen );
        }
    }

    SchWireResponse out;
    out.set_segments( (int) wires.size() );
    out.set_junctions( (int) junctions.size() );
    out.set_history_label( "wire " + std::to_string( wires.size() ) + " segment" + ( wires.size() == 1 ? "" : "s" ) );
    pushRecorded( commit, wx( out.history_label() ) );
    rebuildConnectivity();
    announce( wxS( "Agent: " ) + wx( out.history_label() ) );

    std::string net = pinNet( wires.front(), *sheet );
    out.set_net( net );

    // joining a pin to a net is what a wire is for; a named net losing its name to another is
    // two nets shorted (a point on the wrong wire or label)
    {
        std::vector<std::string> joined;

        for( const std::string& change : netChanges( netsBefore, pinNets(), false, &twin ) )
        {
            // "U6.3: /USB5_N -> /USB6_P": was on a named net
            const size_t      colon = change.find( ": " );
            const std::string was = change.substr( colon + 2, change.find( " -> " ) - colon - 2 );

            if( was != "(none)" && was.rfind( "Net-(", 0 ) != 0 )
                joined.push_back( change );
        }

        if( !joined.empty() )
            note += std::string( note.empty() ? "" : "; " ) + "warning: the wire joins named nets, "
                    + std::to_string( joined.size() ) + " pin(s) changed: " + listChanges( joined )
                    + " (undo {target: schematic} if not meant)";
    }

    if( !net.empty() )
    {
        for( const SCH_SHEET_PATH& s : schematic()->Hierarchy() )
        {
            for( SCH_ITEM* item : s.LastScreen()->Items().OfType( SCH_SYMBOL_T ) )
            {
                auto* symbol = static_cast<SCH_SYMBOL*>( item );

                if( symbol->IsPower() || symbol->GetRef( &s ).StartsWith( wxS( "#" ) ) )
                    continue;

                for( SCH_PIN* pin : symbol->GetPins( &s ) )
                {
                    if( pinNet( pin, s ) == net )
                        out.add_pins( str( symbol->GetRef( &s ) ) + "." + str( pin->GetNumber() ) );
                }
            }
        }
    }
    else
    {
        note += std::string( note.empty() ? "" : "; " ) + "the wire connects to nothing named: put a label on it "
                "(sch_connect a pin on it) or end it on a pin";
    }

    if( std::string shared = sharedNote( schematic()->Hierarchy(), screen ); !shared.empty() )
        note += std::string( note.empty() ? "" : "; " ) + "drawn " + shared + " (the net and pins above: "
                + str( sheet->PathHumanReadable() ) + ")";

    out.set_note( note );
    return out;
}


// ---------------------------------------------------------------------------------------------
// ERC

HANDLER_RESULT<SchErcResponse> KICADD_HANDLER_SCH::handleRunErc( const HANDLER_CONTEXT<SchRunErc>& aCtx )
{
    SCHEMATIC* sch = schematic();

    if( !sch )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNHANDLED, "no schematic open" ) );

    if( auto err = busy() )
        return tl::unexpected( *err );

    // the pin checks read the symbols' libraries (headless nothing has loaded them)
    SYMBOL_LIBRARY_ADAPTER* adapter = PROJECT_SCH::SymbolLibAdapter( &m_context->Prj() );
    adapter->AsyncLoad();
    adapter->BlockUntilLoaded();

    SCH_EDIT_FRAME* frame = editor();

    if( frame )
        frame->ClearErcMarkers();
    else
        SCH_SCREENS( sch->Root() ).DeleteAllMarkers( MARKER_BASE::MARKER_ERC, true );

    KIFACE* cvpcb = nullptr;

    try
    {
        if( KIWAY* kiway = m_context->GetKiway() )
            cvpcb = kiway->KiFACE( KIWAY::FACE_CVPCB );
    }
    catch( ... )
    {
        cvpcb = nullptr;     // footprint pin-map checks need it; the rest runs without
    }

    ERC_TESTER erc( sch );
    erc.RunTests( nullptr, frame, cvpcb, &m_context->Prj(), nullptr );

    if( frame )
        frame->RefreshErcMarkers();

    SHEETLIST_ERC_ITEMS_PROVIDER provider( sch );
    provider.SetSeverities( RPT_SEVERITY_ERROR | RPT_SEVERITY_WARNING );

    SCH_SHEET_LIST       sheets = sch->Hierarchy();
    SCH_RC_ITEM_RESOLVER resolver( sheets );
    UNITS_PROVIDER       units( schIUScale, EDA_UNITS::MM );
    ERC_SETTINGS&        settings = sch->ErcSettings();
    SchErcResponse       out;

    for( int i = 0; i < provider.GetCount(); ++i )
    {
        auto* item = dynamic_cast<ERC_ITEM*>( provider.GetItem( i ).get() );

        if( !item )
            continue;

        SEVERITY severity = settings.GetSeverity( item->GetErrorCode() );

        if( severity == RPT_SEVERITY_ERROR )
            out.set_errors( out.errors() + 1 );
        else if( severity == RPT_SEVERITY_WARNING )
            out.set_warnings( out.warnings() + 1 );
        else
            continue;

        if( severity == RPT_SEVERITY_WARNING && !aCtx.Request.include_warnings() )
            continue;

        RC_JSON::VIOLATION v;
        item->GetJsonViolation( v, &units, severity, resolver );

        SchErcViolation* o = out.add_violations();
        o->set_severity( severity == RPT_SEVERITY_ERROR ? "error" : "warning" );
        o->set_type( str( v.type ) );
        o->set_description( str( v.description ) );

        for( const RC_JSON::AFFECTED_ITEM& affected : v.items )
            o->add_items( str( affected.description ) );

        if( !v.items.empty() )
        {
            o->set_x( v.items[0].pos.x );
            o->set_y( v.items[0].pos.y );
        }

        if( item->MainItemHasSheetPath() )
            o->set_sheet( str( item->GetMainItemSheetPath().PathHumanReadable() ) );
        else if( item->IsSheetSpecific() )
            o->set_sheet( str( item->GetSpecificSheetPath().PathHumanReadable() ) );
    }

    // KiCadD's own: labels a power pin overrules (a short KiCad's ERC does not see)
    for( const std::string& w : overruledLabels( sch ) )
    {
        out.set_errors( out.errors() + 1 );
        SchErcViolation* o = out.add_violations();
        o->set_severity( "error" );
        o->set_type( "kicadd_power_overrules_label" );
        o->set_description( w );
    }

    // ignored: the project's own choice, or KiCad's default (the same in every new project)
    const ERC_SETTINGS defaults( nullptr, "" );

    for( const std::reference_wrapper<RC_ITEM>& item : ERC_ITEM::GetItemsWithSeverities() )
    {
        int code = item.get().GetErrorCode();

        if( code <= 0 || settings.GetSeverity( code ) != RPT_SEVERITY_IGNORE )
            continue;

        if( defaults.GetSeverity( code ) == RPT_SEVERITY_IGNORE )
            out.add_ignored_default( str( item.get().GetSettingsKey() ) );
        else
            out.add_ignored( str( item.get().GetSettingsKey() ) );
    }

    return out;
}


// ---------------------------------------------------------------------------------------------
// Libraries

HANDLER_RESULT<RegisterLibraryResponse>
KICADD_HANDLER_SCH::handleRegisterLibrary( const HANDLER_CONTEXT<RegisterLibrary>& aCtx )
{
    if( !m_context )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNHANDLED, "no project" ) );

    const RegisterLibrary& req = aCtx.Request;
    const wxString         projectDir = m_context->Prj().GetProjectPath();

    if( req.path().empty() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "path is required" ) );

    wxFileName path( wx( req.path() ) );

    if( !path.IsAbsolute() )
        path.MakeAbsolute( projectDir );

    // a .pretty is a directory
    wxString full = path.GetFullPath();

    while( full.EndsWith( wxFileName::GetPathSeparator() ) )
        full.RemoveLast();

    path = wxFileName( full );

    const bool symbols = path.GetExt().CmpNoCase( wxS( "kicad_sym" ) ) == 0;
    const bool footprints = path.GetExt().CmpNoCase( wxS( "pretty" ) ) == 0;

    if( !symbols && !footprints )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                          "a .kicad_sym file (symbols) or a .pretty directory (footprints)" ) );

    if( symbols ? !path.FileExists() : !wxFileName::DirExists( full ) )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "not found: " + str( full ) ) );

    std::string nickname = req.nickname().empty() ? str( path.GetName() ) : req.nickname();

    if( nickname.find_first_of( ":\"" ) != std::string::npos || nickname.empty() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "nickname must not contain ':' or '\"'" ) );

    // inside the project: relative to it, so the project can move
    wxString uri = full;
    wxString prj = projectDir;

    if( !prj.EndsWith( wxFileName::GetPathSeparator() ) )
        prj += wxFileName::GetPathSeparator();

    if( uri.StartsWith( prj ) )
    {
        uri = wxS( "${KIPRJMOD}/" ) + uri.Mid( prj.length() );
        uri.Replace( wxS( "\\" ), wxS( "/" ) );
    }

    RegisterLibraryResponse out;
    std::string             note, existing;

    out.set_nickname( nickname );
    out.set_table( symbols ? "sym-lib-table" : "fp-lib-table" );
    out.set_uri( str( uri ) );

    switch( kicadd::AddProjectLibrary( projectDir, symbols, nickname, str( uri ), "added by KiCadD", note, &existing ) )
    {
    case kicadd::LIBTABLE_RESULT::ADDED:
        out.set_added( true );
        break;

    case kicadd::LIBTABLE_RESULT::PRESENT:
        kicadd::ReloadProjectLibrary( symbols, nickname );
        note = "already in " + out.table() + "; reloaded";
        break;

    case kicadd::LIBTABLE_RESULT::CONFLICT:
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                          "the project already has a library " + nickname + " (" + existing
                                                  + "): give another nickname" ) );

    default:
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, note ) );
    }

    // how many items it holds: symbols through the library manager, footprints by file count
    if( symbols )
    {
        try
        {
            SYMBOL_LIBRARY_ADAPTER* adapter = PROJECT_SCH::SymbolLibAdapter( &m_context->Prj() );
            adapter->LoadOne( wx( nickname ) );
            out.set_items( (int) adapter->GetSymbolNames( wx( nickname ) ).size() );
        }
        catch( ... )
        {
        }
    }
    else
    {
        wxArrayString files;
        out.set_items( (int) wxDir::GetAllFiles( full, &files, wxS( "*.kicad_mod" ), wxDIR_FILES ) );
    }

    out.set_note( note );
    return out;
}


// ---------------------------------------------------------------------------------------------
// Audit

namespace
{

std::string upper( std::string s )
{
    std::transform( s.begin(), s.end(), s.begin(), ::toupper );
    return s;
}

/// "C12" -> "C", "U3A" -> "U"
std::string refPrefix( const std::string& aRef )
{
    size_t i = 0;

    while( i < aRef.size() && std::isalpha( static_cast<unsigned char>( aRef[i] ) ) )
        ++i;

    return upper( aRef.substr( 0, i ) );
}

std::string bareNet( const std::string& aNet )
{
    size_t slash = aNet.rfind( '/' );
    return slash == std::string::npos ? aNet : aNet.substr( slash + 1 );
}

} // namespace


HANDLER_RESULT<SchAuditResponse> KICADD_HANDLER_SCH::handleAudit( const HANDLER_CONTEXT<SchAudit>& aCtx )
{
    if( !schematic() )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNHANDLED, "no schematic open" ) );

    rebuildConnectivity();

    struct PIN_INFO
    {
        std::string ref, number, name, type;
    };

    struct PART
    {
        std::string ref, value, libId, footprint, description, mfr, lcsc;
        int         pins = 0;
        bool        powerIn = false;
    };

    std::map<std::string, std::vector<PIN_INFO>> nets;        // net -> its part pins
    std::map<std::string, PART>                  parts;
    std::set<std::string>                        powerSymbolNets;
    std::set<std::string>                        flagged;     // PWR_FLAG on the net

    for( const SCH_SHEET_PATH& sheet : schematic()->Hierarchy() )
    {
        for( SCH_ITEM* item : sheet.LastScreen()->Items().OfType( SCH_SYMBOL_T ) )
        {
            auto*       symbol = static_cast<SCH_SYMBOL*>( item );
            std::string ref = str( symbol->GetRef( &sheet ) );

            if( symbol->IsPower() || ( !ref.empty() && ref[0] == '#' ) )
            {
                for( SCH_PIN* pin : symbol->GetPins( &sheet ) )
                {
                    std::string net = pinNet( pin, sheet );

                    if( net.empty() )
                        continue;

                    if( upper( str( symbol->GetLibId().GetLibItemName().wx_str() ) ).find( "PWR_FLAG" ) != std::string::npos )
                        flagged.insert( net );
                    else
                        powerSymbolNets.insert( net );
                }

                continue;
            }

            PART& part = parts[ref];
            part.ref = ref;
            part.value = str( symbol->GetField( FIELD_T::VALUE )->GetText() );
            part.libId = str( symbol->GetLibId().Format().wx_str() );
            part.footprint = str( symbol->GetField( FIELD_T::FOOTPRINT )->GetText() );

            if( const SCH_FIELD* d = symbol->GetField( FIELD_T::DESCRIPTION ) )
                part.description = str( d->GetText() );

            if( const SCH_FIELD* f = symbol->GetField( wxS( "Manufacturer Part" ) ) )
                part.mfr = str( f->GetText() );

            if( const SCH_FIELD* f = symbol->GetField( wxS( "LCSC" ) ) )
                part.lcsc = str( f->GetText() );

            for( SCH_PIN* pin : symbol->GetPins( &sheet ) )
            {
                part.pins++;
                std::string type = pinType( pin );
                part.powerIn |= type == "power input" || type == "power_in";

                std::string net = pinNet( pin, sheet );

                if( !net.empty() )
                    nets[net].push_back( { ref, str( pin->GetNumber() ), str( pin->GetShownName() ), type } );
            }
        }
    }

    auto isGround = [&]( const std::string& aNet ) { return groundName( bareNet( aNet ) ); };

    auto isPowerType = []( const std::string& t ) { return t == "power input" || t == "power_in"; };
    auto isOutType = []( const std::string& t ) { return t == "power output" || t == "power_out"; };

    // S3-8: symbols that type no pin as power input (REF3025's untyped pins, OPA333's passive
    // V+ / V-), or type them all bidirectional (EasyEDA's RP2040, boards imported from it): an
    // IC's pins of those types on a supply count when their name says supply
    auto vagueType = []( const std::string& t ) { return t == "passive" || t == "unspecified" || t == "bidirectional"; };

    auto supplyPinName = []( const std::string& aName )
    {
        std::string n = upper( aName );
        std::erase_if( n, []( char c ) { return c == '~' || c == '_' || c == ' '; } );

        if( n.empty() || n.find( "OUT" ) != std::string::npos )
            return false;

        // V-names that are signals, not supplies (VSYNC, VSENSE, VFB, VSET, VADJ)
        for( const char* sig : { "SYNC", "SENS", "SNS", "FB", "SET", "ADJ" } )
        {
            if( n.find( sig ) != std::string::npos )
                return false;
        }

        if( n[0] == 'V' || n[0] == '+' || n[0] == '-' || n == "IN" || n == "PWR" || n == "SUPPLY" )
            return true;

        // AVDD, PVDD, DVCC, PVIN, AVBAT: the supply's name with a domain letter before it
        for( const char* key : { "VDD", "VCC", "VIN", "VBAT" } )
        {
            if( n.find( key ) != std::string::npos )
                return true;
        }

        return false;
    };

    // an IC (U / IC) whose symbol types no pin as power input
    auto untypedIc = [&]( const std::string& aRef )
    {
        auto it = parts.find( aRef );
        const std::string pre = refPrefix( aRef );
        return it != parts.end() && !it->second.powerIn && ( pre == "U" || pre == "IC" );
    };

    // "+3V3", "-5V", "VCC", "VDD_IO", "3V3", "5V", "VOUT_3V3", "P3V3_AUX", "PVDD": a rail by its name
    auto railName = []( const std::string& aNet )
    {
        std::string n = upper( bareNet( aNet ) );

        if( n.empty() )
            return false;

        if( ( n[0] == '+' || n[0] == '-' ) && n.size() > 1 && std::isdigit( (unsigned char) n[1] ) )
            return true;

        // 3V3, 5V, 12V0, 1V8 (and P3V3: a P before it)
        auto voltage = []( std::string aSeg )
        {
            if( aSeg.size() > 1 && aSeg[0] == 'P' && std::isdigit( (unsigned char) aSeg[1] ) )
                aSeg = aSeg.substr( 1 );

            size_t i = 0;

            while( i < aSeg.size() && std::isdigit( (unsigned char) aSeg[i] ) )
                i++;

            if( i == 0 || i >= aSeg.size() || aSeg[i] != 'V' )
                return false;

            for( size_t j = i + 1; j < aSeg.size(); ++j )
            {
                if( !std::isdigit( (unsigned char) aSeg[j] ) )
                    return false;
            }

            return true;
        };

        auto rail = [&]( const std::string& aSeg )
        {
            if( voltage( aSeg ) )
                return true;

            for( const char* key : { "VCC", "VDD", "VIN", "VBAT", "VBUS", "VSYS", "AVDD", "DVDD", "PVDD", "PVIN", "AVCC",
                                     "DVCC", "VEE", "VSS", "V+" } )
            {
                if( aSeg.rfind( key, 0 ) == 0 )
                    return true;
            }

            // VS, VS1, VS+ (not VSYNC, VSENSE)
            return aSeg.rfind( "VS", 0 ) == 0
                   && ( aSeg.size() == 2 || aSeg[2] == '+' || std::isdigit( (unsigned char) aSeg[2] ) );
        };

        if( rail( n ) )
            return true;

        size_t start = 0;

        for( size_t i = 0; i <= n.size(); ++i )
        {
            if( i == n.size() || n[i] == '_' || n[i] == '-' || n[i] == '/' )
            {
                if( i > start && rail( n.substr( start, i - start ) ) )
                    return true;

                start = i + 1;
            }
        }

        return false;
    };

    // supply nets: a power symbol names them, or power pins are on them, or (S3-8) a rail's name
    // with an untyped IC's supply pin on it
    std::set<std::string> supplies;

    for( const auto& [net, pins] : nets )
    {
        if( isGround( net ) )
            continue;

        bool power = powerSymbolNets.count( net ) > 0;

        for( const PIN_INFO& p : pins )
        {
            power |= isPowerType( p.type ) || isOutType( p.type );
            power |= railName( net ) && untypedIc( p.ref ) && vagueType( p.type )
                     && supplyPinName( p.name );
        }

        if( power )
            supplies.insert( net );
    }

    auto isCap = [&]( const PART& p ) { return refPrefix( p.ref ) == "C" && p.pins == 2; };

    auto isConnector = [&]( const PART& p )
    {
        std::string pre = refPrefix( p.ref );
        std::string lib = upper( p.libId );

        if( pre == "U" || pre == "IC" )
            return false;

        // mounting holes, fiducials and test points often take P / J / X references: by their
        // symbol or footprint name (not anywhere in it: "DSUB-9_..._MountingHolesOffset9.12mm")
        std::string fp = upper( p.footprint.substr( p.footprint.find( ':' ) + 1 ) );
        std::string sym = upper( p.libId );

        for( const char* key : { "MOUNTINGHOLE", "MOUNTING_HOLE", "MOUNTING-HOLE", "FIDUCIAL", "TESTPOINT", "TEST_POINT" } )
        {
            if( fp.rfind( key, 0 ) == 0 || sym.find( key ) != std::string::npos )
                return false;
        }

        return pre == "J" || pre == "P" || pre == "CN" || pre == "USB" || pre == "X" || lib.find( "CONN" ) != std::string::npos;
    };

    // a connector a cable from outside plugs into (ESD matters there), not a header, a socket,
    // a board-to-board or a module slot
    auto isExternal = [&]( const PART& p )
    {
        std::string all = upper( p.value + " " + p.libId + " " + p.footprint + " " + p.description );

        for( const char* key : { "USB", "RJ45", "RJ11", "RJ12", "8P8C", "HDMI", "DISPLAYPORT", "DSUB", "D-SUB", "DB9",
                                 "DB15", "DB25", "DE9", "BARREL", "JACK", "AUDIO", "SMA", "BNC", "COAX", "U.FL", "SFP",
                                 "TERMINALBLOCK", "TERMINAL_BLOCK", "SCREW", "PHOENIX", "XT30", "XT60", "DC_POWER",
                                 "CAN_", "RS485", "RS232" } )
        {
            if( all.find( key ) != std::string::npos )
                return true;
        }

        return false;
    };

    // The parts index's class of each part with an LCSC number, asked once and only when a name
    // does not tell ("SM712": EasyEDA's text has no TVS in it). Without an index: names only.
    std::map<std::string, std::string> indexClass;
    bool                               indexAsked = false;

    auto classInIndex = [&]( const PART& p ) -> std::string
    {
        if( p.lcsc.empty() )
            return {};

        if( !indexAsked )
        {
            indexAsked = true;
            json ask = { { "classes", json::array() } };

            for( const auto& [ref, part] : parts )
            {
                if( !part.lcsc.empty() )
                    ask["classes"].push_back( part.lcsc );
            }

            // (JSON through pcbnew's LCSC service: this module must not link the board's messages)
            try
            {
                KIWAY* kiway = m_context->GetKiway();
                auto   service = kiway ? GetKifaceService<KIFACE_KICADD_LCSC_FETCH_SERVICE>( kiway->KiFACE( KIWAY::FACE_PCB ) ) : nullptr;
                json   ans = service ? json::parse( str( service( wx( ask.dump() ), kiway ) ), nullptr, false ) : json();

                if( ans.is_object() && ans.contains( "classes" ) )
                {
                    for( auto& [lcsc, cls] : ans["classes"].items() )
                        indexClass[lcsc] = upper( cls.get<std::string>() );
                }
            }
            catch( ... )
            {
            }
        }

        auto it = indexClass.find( p.lcsc );
        return it == indexClass.end() ? std::string() : it->second;
    };

    auto isProtection = [&]( const PART& p )
    {
        std::string all = upper( p.value + " " + p.mfr + " " + p.libId + " " + p.footprint + " " + p.description );

        if( kicadd::ProtectionSeries( all ) )
            return true;

        for( const char* key : { "TVS", "ESD", "PESD", "SMAJ", "SMBJ", "SMCJ", "SMF", "USBLC", "SRV05", "TPD", "PRTR",
                                 "ESDA", "RCLAMP", "TRANSIL", "SP05", "LESD", "ULC" } )
        {
            if( all.find( key ) != std::string::npos )
                return true;
        }

        // (a connector on the net is no protection, whatever its class says)
        const std::string cls = isConnector( p ) ? std::string() : classInIndex( p );

        for( const char* key : { "TVS", "ESD", "SURGE", "VARISTOR", "DISCHARGE TUBE" } )
        {
            if( cls.find( key ) != std::string::npos )
                return true;
        }

        return false;
    };

    auto isRegulator = [&]( const PART& p )
    {
        std::string all = upper( p.value + " " + p.libId + " " + p.description );

        for( const char* key : { "REGULATOR", "LDO", "1117", "BUCK", "BOOST", "DC-DC", "DCDC", "LM78", "78L", "7805",
                                 "MCP170", "XC62", "RT9", "TPS", "AP2" } )
        {
            if( all.find( key ) != std::string::npos )
                return true;
        }

        return false;
    };

    SchAuditResponse out;

    auto finding = [&]( const char* aCat, const char* aSev, const std::string& aMsg, std::vector<std::string> aRefs )
    {
        SchAuditFinding* f = out.add_findings();
        f->set_category( aCat );
        f->set_severity( aSev );
        f->set_message( aMsg );

        for( const std::string& r : aRefs )
            f->add_refs( r );
    };

    // --- decoupling: every IC power pin on a supply wants a capacitor from that net to ground
    int ics = 0;

    for( const auto& [ref, part] : parts )
    {
        const std::string pre = refPrefix( ref );
        const bool        byName = !part.powerIn && ( pre == "U" || pre == "IC" );

        if( ( !part.powerIn && !byName ) || isCap( part ) || part.pins < 3 || isConnector( part ) )
            continue;

        std::map<std::string, std::vector<std::string>> pinsByNet;

        for( const auto& [net, pins] : nets )
        {
            if( !supplies.count( net ) )
                continue;

            for( const PIN_INFO& p : pins )
            {
                std::vector<std::string>& list = pinsByNet[net];

                const bool power = isPowerType( p.type )
                                   || ( byName && vagueType( p.type )
                                        && supplyPinName( p.name ) );

                if( p.ref == ref && power && std::find( list.begin(), list.end(), p.number ) == list.end() )
                    list.push_back( p.number );
            }

            if( pinsByNet[net].empty() )
                pinsByNet.erase( net );
        }

        if( byName && pinsByNet.empty() )
            continue;

        ics++;
        const std::string typed = byName ? " (its symbol types no pin as power input: taken by pin name and net)" : "";

        for( const auto& [net, numbers] : pinsByNet )
        {
            std::vector<std::string> caps;

            for( const PIN_INFO& p : nets[net] )
            {
                auto it = parts.find( p.ref );

                if( it == parts.end() || !isCap( it->second ) )
                    continue;

                // its other pin on ground
                bool toGround = false;

                for( const auto& [otherNet, otherPins] : nets )
                {
                    if( !isGround( otherNet ) )
                        continue;

                    for( const PIN_INFO& q : otherPins )
                        toGround |= q.ref == p.ref;
                }

                if( toGround )
                {
                    caps.push_back( p.ref );

                    for( const std::string& n : numbers )
                    {
                        SchDecapPair* pair = out.add_decaps();
                        pair->set_ic( ref + "." + n );
                        pair->set_net( net );
                        pair->set_cap( p.ref + "." + p.number );
                    }
                }
            }

            std::string pinText;

            for( const std::string& n : numbers )
                pinText += ( pinText.empty() ? "" : ", " ) + n;

            if( caps.empty() )
            {
                finding( "decoupling", "warning",
                         ref + " (" + part.value + ") power pin(s) " + pinText + " on " + net
                                 + ": no capacitor from " + net + " to ground" + typed,
                         { ref } );
            }
            else if( caps.size() < numbers.size() )
            {
                std::string capText;

                for( const std::string& c : caps )
                    capText += ( capText.empty() ? "" : " " ) + c;

                finding( "decoupling", "info",
                         ref + " has " + std::to_string( numbers.size() ) + " power pins on " + net + " (" + pinText
                                 + ") and " + std::to_string( caps.size() ) + " capacitor(s) there (" + capText
                                 + "): usually one per pin" + typed,
                         { ref } );
            }
        }
    }

    // --- power: every supply has a source
    for( const std::string& net : supplies )
    {
        std::vector<std::string> sources;

        for( const PIN_INFO& p : nets[net] )
        {
            auto it = parts.find( p.ref );

            if( isOutType( p.type ) || ( it != parts.end() && ( isConnector( it->second ) || isRegulator( it->second ) )
                                         && !isPowerType( p.type ) ) )
            {
                sources.push_back( p.ref + "." + p.number );
            }
        }

        if( sources.empty() && !flagged.count( net ) )
        {
            std::vector<std::string> users;

            for( const PIN_INFO& p : nets[net] )
                users.push_back( p.ref + "." + p.number );

            finding( "power", "warning",
                     "supply " + net + " has no source: no power output pin, regulator or connector on it ("
                             + std::to_string( users.size() ) + " pin(s) use it). If it comes from off this "
                             "schematic, a PWR_FLAG says so",
                     users );
        }
    }

    // --- ESD: nets that leave the board through a connector
    int                      connectors = 0;
    std::vector<std::string> internal;

    for( const auto& [ref, part] : parts )
    {
        if( !isConnector( part ) )
            continue;

        connectors++;

        if( !isExternal( part ) )
        {
            internal.push_back( ref );
            continue;
        }

        std::vector<std::string> bare;

        for( const auto& [net, pins] : nets )
        {
            bool onConnector = std::any_of( pins.begin(), pins.end(), [&]( const PIN_INFO& p ) { return p.ref == ref; } );

            if( !onConnector || isGround( net ) )
                continue;

            bool protectedNet = std::any_of( pins.begin(), pins.end(),
                                             [&]( const PIN_INFO& p )
                                             {
                                                 auto it = parts.find( p.ref );
                                                 return it != parts.end() && isProtection( it->second );
                                             } );

            if( !protectedNet )
                bare.push_back( net );
        }

        if( !bare.empty() )
        {
            std::string list;

            for( size_t i = 0; i < bare.size() && i < 8; ++i )
                list += ( i ? ", " : "" ) + bare[i];

            if( bare.size() > 8 )
                list += ", ... (" + std::to_string( bare.size() ) + ")";

            finding( "esd", "info",
                     ref + " (" + part.value + "): " + std::to_string( bare.size() )
                             + " net(s) without a TVS / ESD part: " + list
                             + " (a cable from outside plugs in here)",
                     { ref } );
        }
    }

    if( !internal.empty() )
    {
        std::string list;

        for( size_t i = 0; i < internal.size() && i < 10; ++i )
            list += ( i ? " " : "" ) + internal[i];

        if( internal.size() > 10 )
            list += " ... (" + std::to_string( internal.size() ) + ")";

        finding( "esd", "info",
                 "not checked (headers, sockets, board-to-board, module slots: no outside cable by their "
                 "names): " + list + "; if one does take a cable, its nets want protection too",
                 internal );
    }

    // --- nets with one pin: a label typo, or a pin connected to nothing
    for( const auto& [net, pins] : nets )
    {
        if( pins.size() == 1 && !powerSymbolNets.count( net ) && !flagged.count( net ) )
        {
            finding( "net", "warning",
                     "net " + net + " has one pin only (" + pins[0].ref + "." + pins[0].number
                             + "): a misspelt label, or a missing connection",
                     { pins[0].ref } );
        }
    }

    out.set_ics( ics );
    out.set_power_nets( (int) supplies.size() );
    out.set_connectors( connectors );
    return out;
}


// ---------------------------------------------------------------------------------------------
// New symbols

HANDLER_RESULT<SchCreateSymbolResponse>
KICADD_HANDLER_SCH::handleCreateSymbol( const HANDLER_CONTEXT<SchCreateSymbol>& aCtx )
{
    if( !m_context )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNHANDLED, "no project" ) );

    const SchCreateSymbol& req = aCtx.Request;
    const std::string      name = req.name();

    if( name.empty() || name.find_first_of( ":/\\\"" ) != std::string::npos )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "name is required (no : / \\ \")" ) );

    if( req.pins().empty() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "pins are required" ) );

    static const std::set<std::string> types = { "input",       "output",         "bidirectional", "tri_state",
                                                 "passive",     "power_in",       "power_out",     "open_collector",
                                                 "open_emitter", "no_connect",    "unspecified",   "free" };

    struct PIN
    {
        std::string number, name, type, side;
        bool        hidden;
    };

    std::vector<PIN>      pins;
    std::set<std::string> numbers;

    for( const SchSymbolPin& p : req.pins() )
    {
        PIN pin{ p.number(), p.name().empty() ? "~" : p.name(), p.type().empty() ? "passive" : p.type(), p.side(),
                 p.hidden() };

        std::transform( pin.type.begin(), pin.type.end(), pin.type.begin(), ::tolower );
        std::replace( pin.type.begin(), pin.type.end(), ' ', '_' );

        if( pin.type == "bidi" )
            pin.type = "bidirectional";

        if( pin.number.empty() )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "every pin needs a number" ) );

        if( !numbers.insert( pin.number ).second )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "pin number " + pin.number + " twice" ) );

        if( !types.count( pin.type ) )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                              "pin " + pin.number + ": type " + pin.type + " unknown (input, output, "
                                              "bidirectional, tri_state, passive, power_in, power_out, open_collector, "
                                              "open_emitter, no_connect, unspecified)" ) );

        if( pin.side.empty() )
            pin.side = ( pin.type == "input" || pin.type == "power_in" ) ? "left" : "right";

        if( pin.side == "up" )
            pin.side = "top";

        if( pin.side == "down" )
            pin.side = "bottom";

        if( pin.side != "left" && pin.side != "right" && pin.side != "top" && pin.side != "bottom" )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                              "pin " + pin.number + ": side is left, right, top or bottom" ) );

        pins.push_back( pin );
    }

    // Layout on the 2.54 mm grid: names inside the box, numbers on the pins
    std::map<std::string, std::vector<const PIN*>> bySide;

    for( const PIN& p : pins )
        bySide[p.side].push_back( &p );

    const double grid = 2.54, len = 2.54;
    auto         nameWidth = [&]( const std::vector<const PIN*>& aPins )
    {
        size_t n = 0;

        for( const PIN* p : aPins )
            n = std::max( n, p->name == "~" ? 0 : p->name.size() );

        return n * 1.27 * 0.75;     // 1.27 mm text, about 0.75 of it per character
    };

    const size_t rows = std::max( bySide["left"].size(), bySide["right"].size() );
    const size_t cols = std::max( bySide["top"].size(), bySide["bottom"].size() );
    double       width = std::max( { nameWidth( bySide["left"] ) + nameWidth( bySide["right"] ) + 2 * grid,
                                     ( cols + 1 ) * grid, 2 * grid } );
    double       height = std::max( { ( rows + 1 ) * grid, 2 * grid,
                                      ( !bySide["top"].empty() || !bySide["bottom"].empty() ) ? 4 * grid : 0.0 } );

    width = std::ceil( width / ( 2 * grid ) ) * 2 * grid;      // the pins land on the grid
    height = std::ceil( height / ( 2 * grid ) ) * 2 * grid;

    auto fmt = []( double v )
    {
        char buf[32];
        std::snprintf( buf, sizeof( buf ), "%.4g", std::abs( v ) < 1e-9 ? 0.0 : v );
        return std::string( buf );
    };

    const std::string font = "(effects (font (size 1.27 1.27)))";
    const std::string hiddenFont = "(effects (font (size 1.27 1.27)) (hide yes))";
    const std::string q = sexprQuote( name );
    const std::string refPrefixText = req.reference().empty() ? "U" : req.reference();
    const std::string top = fmt( height / 2 + 1.27 ), bottom = fmt( -height / 2 - 1.27 );

    std::string text = "(symbol " + q + " (pin_names (offset 1.016)) (exclude_from_sim no) (in_bom yes) (on_board yes)\n";
    text += "  (property \"Reference\" " + sexprQuote( refPrefixText ) + " (at " + fmt( -width / 2 ) + " " + top
            + " 0) (effects (font (size 1.27 1.27)) (justify left)))\n";
    text += "  (property \"Value\" " + sexprQuote( req.value().empty() ? name : req.value() ) + " (at "
            + fmt( -width / 2 ) + " " + bottom + " 0) (effects (font (size 1.27 1.27)) (justify left)))\n";
    text += "  (property \"Footprint\" " + sexprQuote( req.footprint() ) + " (at 0 0 0) " + hiddenFont + ")\n";
    text += "  (property \"Datasheet\" " + sexprQuote( req.datasheet() ) + " (at 0 0 0) " + hiddenFont + ")\n";
    text += "  (property \"Description\" " + sexprQuote( req.description() ) + " (at 0 0 0) " + hiddenFont + ")\n";

    if( !req.keywords().empty() )
        text += "  (property \"ki_keywords\" " + sexprQuote( req.keywords() ) + " (at 0 0 0) " + hiddenFont + ")\n";

    if( !req.lcsc().empty() )
        text += "  (property \"LCSC\" " + sexprQuote( req.lcsc() ) + " (at 0 0 0) " + hiddenFont + ")\n";

    if( !req.manufacturer().empty() )
        text += "  (property \"Manufacturer\" " + sexprQuote( req.manufacturer() ) + " (at 0 0 0) " + hiddenFont + ")\n";

    if( !req.mfr_part().empty() )
        text += "  (property \"Manufacturer Part\" " + sexprQuote( req.mfr_part() ) + " (at 0 0 0) " + hiddenFont + ")\n";

    text += "  (symbol " + sexprQuote( name + "_0_1" ) + "\n";
    text += "    (rectangle (start " + fmt( -width / 2 ) + " " + fmt( height / 2 ) + ") (end " + fmt( width / 2 ) + " "
            + fmt( -height / 2 ) + ") (stroke (width 0.254) (type default)) (fill (type background)))\n";
    text += "  )\n";
    text += "  (symbol " + sexprQuote( name + "_1_1" ) + "\n";

    // file coordinates: Y up; a pin's "at" is its connection end, the angle points to the body
    for( const auto& [side, list] : bySide )
    {
        const double n = (double) list.size();

        for( size_t i = 0; i < list.size(); ++i )
        {
            const PIN* p = list[i];
            double     along = ( ( n - 1 ) / 2 - (double) i ) * grid;     // first pin top / left
            double     x = 0, y = 0;
            int        angle = 0;

            if( side == "left" )        { x = -width / 2 - len; y = along; angle = 0; }
            else if( side == "right" )  { x = width / 2 + len;  y = along; angle = 180; }
            else if( side == "top" )    { x = -along; y = height / 2 + len;  angle = 270; }
            else                        { x = -along; y = -height / 2 - len; angle = 90; }

            text += "    (pin " + p->type + " line (at " + fmt( x ) + " " + fmt( y ) + " " + std::to_string( angle )
                    + ") (length " + fmt( len ) + ")" + ( p->hidden ? " (hide yes)" : "" ) + " (name "
                    + sexprQuote( p->name ) + " " + font + ") (number " + sexprQuote( p->number ) + " " + font + "))\n";
        }
    }

    text += "  )\n)\n";

    std::vector<LIB_SYMBOL*> parsed;

    try
    {
        parsed = SCH_IO_KICAD_SEXPR::ParseLibSymbols( text, "KiCadD symbol" );
    }
    catch( const IO_ERROR& e )
    {
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "symbol not made: " + str( e.What() ) ) );
    }

    if( parsed.empty() )
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "symbol not made" ) );

    for( size_t i = 1; i < parsed.size(); ++i )
        delete parsed[i];

    std::unique_ptr<LIB_SYMBOL> sym( parsed[0] );
    sym->SetLibId( LIB_ID( wxS( "kicadd" ), wx( name ) ) );

    const wxString   projectDir = m_context->Prj().GetProjectPath();
    wxFileName       lib( projectDir, wxS( "kicadd.kicad_sym" ) );
    SchCreateSymbolResponse out;
    std::string      note;

    try
    {
        SCH_IO_KICAD_SEXPR io;

        if( !lib.FileExists() )
            io.CreateLibrary( lib.GetFullPath() );

        if( io.LoadSymbol( lib.GetFullPath(), wx( name ) ) && !req.replace() )
            return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST,
                                              "kicadd:" + name + " exists already (replace=true overwrites it)" ) );

        io.SaveSymbol( lib.GetFullPath(), std::move( sym ) );
    }
    catch( const IO_ERROR& e )
    {
        return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, "saving " + str( lib.GetFullPath() ) + ": "
                                                                                 + str( e.What() ) ) );
    }

    switch( kicadd::AddProjectLibrary( projectDir, true, "kicadd", "${KIPRJMOD}/kicadd.kicad_sym",
                                       "symbols made by KiCadD", note ) )
    {
    case kicadd::LIBTABLE_RESULT::ADDED:
        out.set_registered( true );
        break;

    case kicadd::LIBTABLE_RESULT::CONFLICT:
        note = "the project has another library named kicadd: the symbol is in kicadd.kicad_sym but not reachable "
               "as kicadd:" + name;
        break;

    default:
        break;
    }

    kicadd::ReloadProjectLibrary( true, "kicadd" );

    if( !req.footprint().empty() )
    {
        if( std::string problem = kicadd::FootprintProblem( req.footprint() ); !problem.empty() )
            note += std::string( note.empty() ? "" : "; " ) + problem
                    + ": make it (lib_create_footprint) or fix the symbol's footprint (replace=true)";
    }

    out.set_lib_id( "kicadd:" + name );
    out.set_file( str( lib.GetFullPath() ) );
    out.set_pins( (int) pins.size() );
    out.set_width( width );
    out.set_height( height );
    out.set_note( note );
    return out;
}


bool KICADD_HANDLER_SCH::pushRecorded( kicadd::KICADD_SCH_COMMIT& aCommit, const wxString& aWhat )
{
    aCommit.Push( wxS( "Agent: " ) + aWhat );

    kicadd::SCH_EDIT edit = aCommit.TakeEdit( str( aWhat ) );
    edit.root = schematic()->Root().m_Uuid;

    if( edit.changes.empty() )
        return false;

    // edits of a schematic that was closed since are no use
    if( !m_undo.empty() && m_undo.back().root != edit.root )
        m_undo.clear();

    m_undo.push_back( std::move( edit ) );
    m_redo.clear();

    // the agent's history is for its last steps, not a full record
    if( m_undo.size() > 50 )
        m_undo.erase( m_undo.begin() );

    return true;
}


void KICADD_HANDLER_SCH::applyEdit( const kicadd::SCH_EDIT& aEdit, bool aUndo, SchHistoryResponse& aOut )
{
    using kicadd::SCH_CHANGE;

    std::set<SCH_SCREEN*> screens;

    for( const SCH_SHEET_PATH& sheet : schematic()->Hierarchy() )
        screens.insert( sheet.LastScreen() );

    // taken off by this commit: no longer there for what comes after it (sch_move takes a label
    // off and puts a copy with the same id back; undoing it removes the one and gives the other)
    std::set<SCH_ITEM*> taking;

    auto live = [&taking]( SCH_SCREEN* aScreen, const KIID& aId ) -> SCH_ITEM*
    {
        for( SCH_ITEM* item : aScreen->Items() )
        {
            if( item->m_Uuid == aId && !taking.count( item ) )
                return item;
        }

        return nullptr;
    };

    auto same = []( const SCH_ITEM* a, const SCH_ITEM* b )
    {
        return kicadd::SameSchItem( a, b );
    };

    SCH_COMMIT commit( m_context->GetToolManager() );
    bool       sheets = false;
    int        items = 0, changed = 0, already = 0;

    // backwards for undo: a wire split by the edit comes back before what was split off goes
    for( size_t k = 0; k < aEdit.changes.size(); ++k )
    {
        const SCH_CHANGE& c = *aEdit.changes[aUndo ? aEdit.changes.size() - 1 - k : k];

        if( !screens.count( c.screen ) )
        {
            changed++;   // its sheet is gone
            continue;
        }

        SCH_ITEM*       now = live( c.screen, c.id );
        const SCH_ITEM* from = aUndo ? c.after.get() : c.before.get();   // the state the edit left / found
        const SCH_ITEM* to = aUndo ? c.before.get() : c.after.get();     // the state to put back
        const bool      take = aUndo ? c.kind == SCH_CHANGE::ADDED : c.kind == SCH_CHANGE::REMOVED;
        const bool      give = aUndo ? c.kind == SCH_CHANGE::REMOVED : c.kind == SCH_CHANGE::ADDED;

        if( take )
        {
            if( !now )
                already++;
            else if( !same( now, from ) )
                changed++;
            else
            {
                sheets |= now->Type() == SCH_SHEET_T;
                commit.Remove( now, c.screen );
                taking.insert( now );
                items++;
            }
        }
        else if( give )
        {
            if( now )
            {
                already++;
            }
            else
            {
                SCH_ITEM* copy = static_cast<SCH_ITEM*>( to->Clone() );
                copy->SetParent( nullptr );
                sheets |= copy->Type() == SCH_SHEET_T;
                commit.Add( copy, c.screen );
                items++;
            }
        }
        else   // modified
        {
            if( !now || same( now, to ) )
                ( now ? already : changed )++;
            else if( !same( now, from ) )
                changed++;
            else
            {
                commit.Modify( now, c.screen );
                SCH_ITEM* image = static_cast<SCH_ITEM*>( to->Clone() );
                now->SwapItemData( image );
                delete image;
                sheets |= now->Type() == SCH_SHEET_T;
                items++;
            }
        }
    }

    aOut.set_label( aEdit.label );
    aOut.set_items( items );
    aOut.set_changed( changed );
    aOut.set_already( already );
    aOut.set_ok( items > 0 );

    if( commit.Empty() )
    {
        commit.Revert();
        return;
    }

    commit.Push( wxS( "Agent: " ) + wxString( aUndo ? "undo " : "redo " ) + wx( aEdit.label ) );

    if( sheets )
        hierarchyChanged();

    rebuildConnectivity();
    announce( wxS( "Agent: " ) + wxString( aUndo ? "undid " : "redid " ) + wx( aEdit.label ) );
}


HANDLER_RESULT<SchHistoryResponse> KICADD_HANDLER_SCH::handleUndo( const HANDLER_CONTEXT<SchUndo>& aCtx )
{
    if( !schematic() )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNHANDLED, "no schematic open" ) );

    if( auto err = busy() )
        return tl::unexpected( *err );

    const bool          redo = aCtx.Request.redo();

    for( auto* list : { &m_undo, &m_redo } )
    {
        if( !list->empty() && list->back().root != schematic()->Root().m_Uuid )
            list->clear();
    }

    auto&               from = redo ? m_redo : m_undo;
    auto&               to = redo ? m_undo : m_redo;
    SchHistoryResponse out;

    if( !from.empty() )
    {
        kicadd::SCH_EDIT edit = std::move( from.back() );
        from.pop_back();
        applyEdit( edit, !redo, out );

        // done, done already in the editor, or left as is because it was changed since: off this
        // list either way (one that cannot be applied would block every older one)
        if( out.ok() || out.changed() == 0 )
            to.push_back( std::move( edit ) );
    }

    out.set_undo_size( (int) m_undo.size() );
    out.set_redo_size( (int) m_redo.size() );

    if( !m_undo.empty() )
        out.set_next_undo( m_undo.back().label );

    return out;
}


HANDLER_RESULT<SchConnectResponse> KICADD_HANDLER_SCH::handleSetFields( const HANDLER_CONTEXT<SchSetFields>& aCtx )
{
    if( !schematic() )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNHANDLED, "no schematic open" ) );

    if( auto err = busy() )
        return tl::unexpected( *err );

    SchConnectResponse        out;
    kicadd::KICADD_SCH_COMMIT commit( m_context->GetToolManager() );
    std::vector<std::string>  renamed;
    const SCH_SHEET_LIST      hierarchy = schematic()->Hierarchy();
    std::set<std::string>     changed;      // every instance's reference an edit reached
    std::set<SCH_SYMBOL*>     sharedSaid;   // symbols in a shared sheet file, said once

    auto mandatory = []( const std::string& aName ) -> std::optional<FIELD_T>
    {
        std::string n = upper( aName );

        if( n == "VALUE" )       return FIELD_T::VALUE;
        if( n == "FOOTPRINT" )   return FIELD_T::FOOTPRINT;
        if( n == "DATASHEET" )   return FIELD_T::DATASHEET;
        if( n == "DESCRIPTION" ) return FIELD_T::DESCRIPTION;
        return std::nullopt;
    };

    for( const SchFieldEdit& edit : aCtx.Request.parts() )
    {
        auto symbols = findSymbols( edit.ref() );

        if( symbols.empty() )
        {
            out.add_errors( "no part " + edit.ref() );
            continue;
        }

        std::string             bad;
        std::optional<wxString> newRef;   // Reference: the part renumbered, all its units

        for( const auto& [name, text] : edit.fields() )
        {
            if( upper( name ) == "REFERENCE" )
            {
                wxString r = wx( text ).Trim().Trim( false );

                if( r.IsEmpty() || r.Contains( wxS( " " ) ) || !wxIsdigit( r.Last() ) || !wxIsalpha( r[0] ) )
                    bad = "Reference is a designator like R12";
                else if( r != wx( edit.ref() ) && !findSymbols( str( r ) ).empty() )
                    bad = "another part is " + str( r ) + " already; give a reference that is free";
                else if( r != wx( edit.ref() ) )
                    newRef = r;
            }
            else if( name.empty() )
            {
                bad = "a field needs a name";
            }
        }

        for( const std::string& name : edit.remove() )
        {
            if( mandatory( name ) || upper( name ) == "REFERENCE" )
                bad = name + " cannot be removed (it is one of the symbol's own fields; set it to \"\")";
        }

        if( !bad.empty() )
        {
            out.add_errors( edit.ref() + ": " + bad );
            continue;
        }

        bool shapes = false;   // fields other than the Reference: on the symbol, every instance

        for( const auto& [name, text] : edit.fields() )
            shapes |= upper( name ) != "REFERENCE";

        shapes |= edit.remove_size() > 0;

        for( auto& [symbol, sheet] : symbols )
        {
            commit.Modify( symbol, sheet.LastScreen() );
            changed.insert( str( symbol->GetRef( &sheet, false ) ) );

            // a sheet file used more than once: the fields are the symbol's, so every instance's
            // part changes; the Reference and the DNP / exclude flags are per instance
            if( std::vector<SCH_SHEET_PATH> inst = instancesOf( hierarchy, sheet.LastScreen() );
                shapes && inst.size() > 1 )
            {
                std::string refs;

                for( const SCH_SHEET_PATH& p : inst )
                {
                    changed.insert( str( symbol->GetRef( &p, false ) ) );
                    refs += ( refs.empty() ? "" : " " ) + str( symbol->GetRef( &p, false ) );
                }

                if( sharedSaid.insert( symbol ).second && out.notes_size() < 6 )
                    out.add_notes( edit.ref() + ": " + sharedNote( hierarchy, sheet.LastScreen() ) + " (" + refs
                                   + ") take the fields; only the Reference"
                                   + ( edit.has_dnp() || edit.has_exclude_from_bom() || edit.has_exclude_from_board()
                                                       || edit.has_exclude_from_sim() || edit.has_exclude_from_pos()
                                               ? std::string( " and the DNP / exclude flags are" )
                                               : std::string( " is" ) )
                                   + " per instance" );
            }

            if( newRef )
                symbol->SetRef( &sheet, *newRef );

            for( const auto& [name, text] : edit.fields() )
            {
                SCH_FIELD* field = nullptr;

                if( upper( name ) == "REFERENCE" )
                    continue;

                if( std::optional<FIELD_T> id = mandatory( name ) )
                {
                    field = symbol->GetField( *id );
                }
                else if( !( field = symbol->GetField( wx( name ) ) ) )
                {
                    field = symbol->AddField( SCH_FIELD( symbol, FIELD_T::USER, wx( name ) ) );
                    field->SetPosition( symbol->GetPosition() );
                    field->SetVisible( false );
                }

                if( field->GetId() == FIELD_T::VALUE )
                    symbol->SetValueFieldText( wx( text ) );
                else if( field->GetId() == FIELD_T::FOOTPRINT )
                    symbol->SetFootprintFieldText( wx( text ) );
                else
                    field->SetText( wx( text ) );
            }

            for( const std::string& name : edit.remove() )
                symbol->RemoveField( wx( name ) );

            if( edit.has_dnp() )
                symbol->SetDNP( edit.dnp(), &sheet );

            if( edit.has_exclude_from_bom() )
                symbol->SetExcludedFromBOM( edit.exclude_from_bom(), &sheet );

            if( edit.has_exclude_from_board() )
                symbol->SetExcludedFromBoard( edit.exclude_from_board(), &sheet );

            if( edit.has_exclude_from_sim() )
                symbol->SetExcludedFromSim( edit.exclude_from_sim(), &sheet );

            if( edit.has_exclude_from_pos() )
                symbol->SetExcludedFromPosFiles( edit.exclude_from_pos(), &sheet );
        }

        for( const auto& [name, text] : edit.fields() )
        {
            if( mandatory( name ) == FIELD_T::FOOTPRINT && !text.empty() )
            {
                if( std::string problem = kicadd::FootprintProblem( text ); !problem.empty() )
                    out.add_errors( edit.ref() + ": " + problem + " (set anyway; sync_pcb will not find it)" );
            }
        }

        if( newRef )
        {
            renamed.push_back( edit.ref() + " -> " + str( *newRef )
                               + ( symbols.size() > 1 ? " (" + std::to_string( symbols.size() ) + " units)" : "" ) );
        }

        out.set_done( out.done() + 1 );
    }

    // parts changed: every instance's that took the edit (R4 R15 R26 R37 for one shared symbol)
    if( out.done() )
        out.set_done( (int) changed.size() );

    if( out.done() )
    {
        out.set_history_label( "set fields of " + std::to_string( out.done() ) + " part(s)"
                               + ( renamed.size() == 1 ? " (" + renamed.front() + ")"
                                   : renamed.empty() ? std::string() : " (" + std::to_string( renamed.size() ) + " renumbered)" ) );

        if( !renamed.empty() )
        {
            std::string list;

            for( size_t i = 0; i < renamed.size() && i < 10; ++i )
                list += ( list.empty() ? "" : ", " ) + renamed[i];

            out.add_warnings( "renumbered " + list + ( renamed.size() > 10 ? ", ..." : "" ) + "; sync_pcb gives "
                              "their footprints the new references (the board's place and routing stay)" );
        }
        pushRecorded( commit, wx( out.history_label() ) );
        rebuildConnectivity();
        announce( wxS( "Agent: " ) + wx( out.history_label() ) );
    }
    else
    {
        commit.Revert();
    }

    return out;
}


// ---------------------------------------------------------------------------------------------
// sch_text (beta.23): the schematic's notes: texts, text boxes, shapes and graphic lines

namespace
{

/// what a note item is, as sch_text names it ("" for anything else: labels, wires ...)
std::string noteKind( const SCH_ITEM* aItem )
{
    switch( aItem->Type() )
    {
    case SCH_TEXT_T:    return "text";
    case SCH_TEXTBOX_T: return "textbox";
    case SCH_LINE_T:    return static_cast<const SCH_LINE*>( aItem )->IsGraphicLine() ? "line" : "";
    case SCH_SHAPE_T:
        switch( static_cast<const SCH_SHAPE*>( aItem )->GetShape() )
        {
        case SHAPE_T::RECTANGLE: return "rect";
        case SHAPE_T::CIRCLE:    return "circle";
        case SHAPE_T::ARC:       return "arc";
        case SHAPE_T::POLY:      return "poly";
        case SHAPE_T::BEZIER:    return "bezier";
        default:                 return "shape";
        }
    default: return "";
    }
}


std::string noteId( const SCH_ITEM* aItem )
{
    return aItem->m_Uuid.AsStdString().substr( 0, 8 );
}


void describeNote( const SCH_ITEM* aItem, const std::string& aSheet, SchTextItem* aOut )
{
    aOut->set_id( noteId( aItem ) );
    aOut->set_kind( noteKind( aItem ) );
    aOut->set_sheet( aSheet );

    auto pt = [&]( const VECTOR2I& aP )
    {
        aOut->add_points( std::round( mm( aP.x ) * 1000 ) / 1000 );
        aOut->add_points( std::round( mm( aP.y ) * 1000 ) / 1000 );
    };

    auto text = [&]( const EDA_TEXT* aText )
    {
        aOut->set_text( str( aText->GetText() ) );
        aOut->set_size( std::round( mm( aText->GetTextHeight() ) * 1000 ) / 1000 );
        aOut->set_angle( aText->GetTextAngle().AsDegrees() );
        aOut->set_justify( aText->GetHorizJustify() == GR_TEXT_H_ALIGN_LEFT    ? "left"
                           : aText->GetHorizJustify() == GR_TEXT_H_ALIGN_RIGHT ? "right"
                                                                               : "center" );
    };

    if( aItem->Type() == SCH_TEXT_T )
    {
        const auto* t = static_cast<const SCH_TEXT*>( aItem );
        pt( t->GetPosition() );
        text( t );
        return;
    }

    if( aItem->Type() == SCH_LINE_T )
    {
        const auto* l = static_cast<const SCH_LINE*>( aItem );
        pt( l->GetStartPoint() );
        pt( l->GetEndPoint() );
        aOut->set_width( std::round( mm( l->GetLineWidth() ) * 1000 ) / 1000 );
        return;
    }

    const auto* s = static_cast<const SCH_SHAPE*>( aItem );

    switch( s->GetShape() )
    {
    case SHAPE_T::CIRCLE:
        pt( s->GetCenter() );
        aOut->set_radius( std::round( mm( s->GetRadius() ) * 1000 ) / 1000 );
        break;

    case SHAPE_T::ARC:
        pt( s->GetStart() );
        pt( s->GetArcMid() );
        pt( s->GetEnd() );
        break;

    case SHAPE_T::POLY:
        if( s->GetPolyShape().OutlineCount() )
        {
            const SHAPE_LINE_CHAIN& c = s->GetPolyShape().COutline( 0 );

            for( int i = 0; i < c.PointCount(); ++i )
                pt( c.CPoint( i ) );
        }

        break;

    default:
        pt( s->GetStart() );
        pt( s->GetEnd() );
        break;
    }

    aOut->set_width( std::round( mm( s->GetStroke().GetWidth() ) * 1000 ) / 1000 );
    aOut->set_fill( s->IsSolidFill() );

    if( aItem->Type() == SCH_TEXTBOX_T )
        text( static_cast<const SCH_TEXTBOX*>( aItem ) );
}

} // namespace


HANDLER_RESULT<SchTextResponse> KICADD_HANDLER_SCH::handleText( const HANDLER_CONTEXT<SchText>& aCtx )
{
    if( !schematic() )
        return tl::unexpected( makeError( ApiStatusCode::AS_UNHANDLED, "no schematic open" ) );

    if( auto err = busy() )
        return tl::unexpected( *err );

    const SchText& req = aCtx.Request;
    auto bad = [&]( const std::string& aMsg ) { return tl::unexpected( makeError( ApiStatusCode::AS_BAD_REQUEST, aMsg ) ); };
    SchTextResponse out;

    // every sheet file once (a file used by several sheets: its first path names it)
    struct PLACE { SCH_SCREEN* screen; std::string path; };
    std::vector<PLACE>        places;
    std::set<SCH_SCREEN*>     seen;
    std::optional<SCH_SHEET_PATH> only;

    if( !req.sheet().empty() )
    {
        std::string err;
        only = findSheet( req.sheet(), err );

        if( !only )
            return bad( err );
    }
    else if( req.area_size() )
    {
        only = schematic()->Hierarchy().front();   // an area is a place on one sheet: the root unless said
    }

    for( const SCH_SHEET_PATH& path : schematic()->Hierarchy() )
    {
        if( only && path.LastScreen() != only->LastScreen() )
            continue;

        // the sheet asked for names its file (not the file's first instance)
        if( seen.insert( path.LastScreen() ).second )
            places.push_back( { path.LastScreen(), str( ( only ? *only : path ).PathHumanReadable() ) } );
    }

    struct NOTE { SCH_ITEM* item; const PLACE* place; };
    std::vector<NOTE> notes;

    for( const PLACE& p : places )
    {
        for( SCH_ITEM* item : p.screen->Items() )
        {
            if( !noteKind( item ).empty() )
                notes.push_back( { item, &p } );
        }
    }

    // the selection: area, kinds (the sheet above)
    std::optional<BOX2I>  area;
    std::set<std::string> kinds;

    if( req.area_size() )
    {
        if( req.area_size() != 4 )
            return bad( "area is [x0, y0, x1, y1] mm" );

        VECTOR2I p0( iu( std::min( req.area( 0 ), req.area( 2 ) ) ), iu( std::min( req.area( 1 ), req.area( 3 ) ) ) );
        VECTOR2I p1( iu( std::max( req.area( 0 ), req.area( 2 ) ) ), iu( std::max( req.area( 1 ), req.area( 3 ) ) ) );
        area = BOX2I( p0, p1 - p0 );
    }

    static const std::set<std::string> known = { "text", "textbox", "line", "rect", "circle", "arc", "poly", "bezier" };

    for( const std::string& k : req.kinds() )
    {
        if( !known.count( k ) )
            return bad( "kinds: " + k + "? (text, textbox, line, rect, circle, arc, poly)" );

        kinds.insert( k );
    }

    auto selected = [&]( const SCH_ITEM* aItem )
    {
        return ( kinds.empty() || kinds.count( noteKind( aItem ) ) ) && ( !area || area->Contains( aItem->GetBoundingBox() ) );
    };

    const bool selecting = area || !kinds.empty() || only;
    const bool listing = req.add().empty() && req.edit().empty() && req.remove().empty() && req.move_by().empty()
                         && !req.remove_selected();

    if( listing )
    {
        for( const NOTE& n : notes )
        {
            if( selected( n.item ) )
                describeNote( n.item, n.place->path, out.add_items() );
        }

        return out;
    }

    auto find = [&]( const SchTextSpec& aSpec, std::string& aWhy ) -> const NOTE*
    {
        std::vector<const NOTE*> hits;
        std::string              id = aSpec.id();
        std::transform( id.begin(), id.end(), id.begin(), ::tolower );

        // match: the whole text, else (none has it) a part of one: the list shows a long text cut
        for( const bool whole : { true, false } )
        {
            for( const NOTE& n : notes )
            {
                bool hit = false;

                if( !id.empty() )
                {
                    hit = n.item->m_Uuid.AsStdString().rfind( id, 0 ) == 0;
                }
                else if( !aSpec.match().empty() && ( n.item->Type() == SCH_TEXT_T || n.item->Type() == SCH_TEXTBOX_T ) )
                {
                    const wxString& text = dynamic_cast<const EDA_TEXT*>( n.item )->GetText();
                    hit = whole ? text == wx( aSpec.match() ) : text.Contains( wx( aSpec.match() ) );
                }

                if( hit )
                    hits.push_back( &n );
            }

            if( !hits.empty() || !id.empty() )
                break;
        }

        std::string what = !id.empty() ? "id " + aSpec.id() : "\"" + aSpec.match() + "\"";

        if( id.empty() && aSpec.match().empty() )
            aWhy = "(no id or match)";
        else if( hits.empty() )
            aWhy = what + " (no such text or graphic" + ( only ? " on that sheet" : "" ) + ")";
        else if( hits.size() > 1 )
            aWhy = what + " (" + std::to_string( hits.size() ) + " items: give the id)";

        return hits.size() == 1 ? hits.front() : nullptr;
    };

    // a spec onto an item (aNew: defaults for what is not given)
    auto apply = [&]( SCH_ITEM* aItem, const SchTextSpec& aSpec, bool aNew, std::string& aErr )
    {
        const std::string kind = noteKind( aItem );
        EDA_TEXT*         text = dynamic_cast<EDA_TEXT*>( aItem );

        if( !aNew && !aSpec.kind().empty() && aSpec.kind() != kind )
        {
            aErr = "a " + kind + " stays one (remove it and add a " + aSpec.kind() + ")";
            return;
        }

        if( !text && ( aSpec.has_text() || aSpec.has_size() || aSpec.has_angle() || aSpec.has_justify() || aSpec.has_bold()
                       || aSpec.has_italic() ) )
        {
            aErr = "a " + kind + " has no text (text, size, angle, justify are a text's or a text box's)";
            return;
        }

        if( aSpec.points_size() % 2 )
        {
            aErr = "points are [x, y] pairs";
            return;
        }

        std::vector<VECTOR2I> p;

        for( int i = 0; i + 1 < aSpec.points_size(); i += 2 )
            p.emplace_back( iu( aSpec.points( i ) ), iu( aSpec.points( i + 1 ) ) );

        if( aNew && p.empty() )
        {
            aErr = kind == "text" ? "give at [x, y]" : "give points";
            return;
        }

        auto need = [&]( size_t aCount, const char* aWhat )
        {
            if( p.size() != aCount )
                aErr = "a " + kind + " takes " + aWhat;

            return p.size() == aCount;
        };

        if( !p.empty() )
        {
            if( kind == "text" )
            {
                if( !need( 1, "one point (at)" ) )
                    return;

                static_cast<SCH_TEXT*>( aItem )->SetPosition( p[0] );
            }
            else if( kind == "textbox" || kind == "rect" )
            {
                if( !need( 2, "two corners [[x0, y0], [x1, y1]]" ) )
                    return;

                VECTOR2I lo( std::min( p[0].x, p[1].x ), std::min( p[0].y, p[1].y ) );
                VECTOR2I hi( std::max( p[0].x, p[1].x ), std::max( p[0].y, p[1].y ) );

                if( hi.x - lo.x < iu( 0.5 ) || hi.y - lo.y < iu( 0.5 ) )
                {
                    aErr = "a " + kind + " of at least 0.5 x 0.5 mm";
                    return;
                }

                static_cast<SCH_SHAPE*>( aItem )->SetStart( lo );
                static_cast<SCH_SHAPE*>( aItem )->SetEnd( hi );
            }
            else if( kind == "line" )
            {
                if( !need( 2, "two points (more: a poly)" ) )
                    return;

                if( p[0] == p[1] )
                {
                    aErr = "a line's two points are the same";
                    return;
                }

                static_cast<SCH_LINE*>( aItem )->SetStartPoint( p[0] );
                static_cast<SCH_LINE*>( aItem )->SetEndPoint( p[1] );
            }
            else if( kind == "arc" )
            {
                if( !need( 3, "three points: start, one on the arc, end" ) )
                    return;

                VECTOR2L a = p[1] - p[0], c = p[2] - p[0];

                if( std::abs( (double) a.x * c.y - (double) a.y * c.x ) < iu( 0.01 ) * (double) std::max<long long>( 1, c.EuclideanNorm() ) )
                {
                    aErr = "an arc's three points are on one line";
                    return;
                }

                static_cast<SCH_SHAPE*>( aItem )->SetArcGeometry( p[0], p[1], p[2] );
            }
            else if( kind == "circle" )
            {
                if( !need( 1, "its centre [[x, y]] and radius" ) )
                    return;

                auto* s = static_cast<SCH_SHAPE*>( aItem );
                int   r = aSpec.has_radius() ? iu( aSpec.radius() ) : s->GetRadius();
                s->SetCenter( p[0] );
                s->SetEnd( p[0] + VECTOR2I( r, 0 ) );
            }
            else if( kind == "poly" )
            {
                if( p.size() < 2 )
                {
                    aErr = "a poly takes 2 or more points";
                    return;
                }

                static_cast<SCH_SHAPE*>( aItem )->SetPolyPoints( p );
            }
            else
            {
                aErr = "a " + kind + "'s points are not changed here (by moves it)";
                return;
            }
        }

        if( aSpec.has_radius() )
        {
            if( kind != "circle" || aSpec.radius() < 0.1 )
            {
                aErr = kind != "circle" ? "radius is a circle's" : "a circle's radius is at least 0.1 mm";
                return;
            }

            if( p.empty() )
            {
                auto* s = static_cast<SCH_SHAPE*>( aItem );
                s->SetEnd( s->GetCenter() + VECTOR2I( iu( aSpec.radius() ), 0 ) );
            }
        }
        else if( aNew && kind == "circle" )
        {
            aErr = "a circle takes a radius";
            return;
        }

        if( aSpec.has_text() )
        {
            if( aSpec.text().empty() && kind == "text" )
            {
                aErr = "a text is not empty (remove takes one away)";
                return;
            }

            text->SetText( wx( aSpec.text() ) );
        }
        else if( aNew && kind == "text" )
        {
            aErr = "give the text";
            return;
        }

        if( aSpec.has_size() )
        {
            if( aSpec.size() < 0.2 || aSpec.size() > 50 )
            {
                aErr = "size is the text height in mm (0.2 - 50; KiCad's default 1.27)";
                return;
            }

            text->SetTextSize( VECTOR2I( iu( aSpec.size() ), iu( aSpec.size() ) ) );
        }

        if( aSpec.has_angle() )
        {
            int a = (int) std::lround( aSpec.angle() );

            if( a != aSpec.angle() || ( a % 90 ) || a < 0 || a > 270 )
            {
                aErr = "angle is 0, 90, 180 or 270";
                return;
            }

            // a schematic text reads left to right or bottom to top: 180 / 270 are 0 / 90 justified the other way
            text->SetTextAngle( a % 180 ? ANGLE_VERTICAL : ANGLE_HORIZONTAL );

            if( a >= 180 && !aSpec.has_justify() )
                text->SetHorizJustify( GR_TEXT_H_ALIGN_RIGHT );
        }

        if( aSpec.has_justify() )
        {
            if( aSpec.justify() == "left" )
                text->SetHorizJustify( GR_TEXT_H_ALIGN_LEFT );
            else if( aSpec.justify() == "right" )
                text->SetHorizJustify( GR_TEXT_H_ALIGN_RIGHT );
            else if( aSpec.justify() == "center" )
                text->SetHorizJustify( GR_TEXT_H_ALIGN_CENTER );
            else
            {
                aErr = "justify is left, center or right";
                return;
            }
        }

        if( aSpec.has_bold() )
            text->SetBold( aSpec.bold() );

        if( aSpec.has_italic() )
            text->SetItalic( aSpec.italic() );

        if( aSpec.has_width() || aSpec.has_style() )
        {
            if( kind == "text" )
            {
                aErr = "width / style are a line's or a shape's";
                return;
            }

            if( aSpec.has_width() && ( aSpec.width() < 0 || aSpec.width() > 5 ) )
            {
                aErr = "width is the line's, 0 (the default) - 5 mm";
                return;
            }

            static const std::map<std::string, LINE_STYLE> styles = { { "solid", LINE_STYLE::SOLID }, { "dash", LINE_STYLE::DASH },
                                                                      { "dot", LINE_STYLE::DOT }, { "dash_dot", LINE_STYLE::DASHDOT } };
            auto style = styles.find( aSpec.style() );

            if( aSpec.has_style() && style == styles.end() )
            {
                aErr = "style is solid, dash, dot or dash_dot";
                return;
            }

            STROKE_PARAMS stroke = aItem->Type() == SCH_LINE_T ? static_cast<SCH_LINE*>( aItem )->GetStroke()
                                                               : static_cast<SCH_SHAPE*>( aItem )->GetStroke();

            if( aSpec.has_width() )
                stroke.SetWidth( iu( aSpec.width() ) );

            if( aSpec.has_style() )
                stroke.SetLineStyle( style->second );

            if( aItem->Type() == SCH_LINE_T )
                static_cast<SCH_LINE*>( aItem )->SetStroke( stroke );
            else
                static_cast<SCH_SHAPE*>( aItem )->SetStroke( stroke );
        }

        if( aSpec.has_fill() )
        {
            if( kind != "rect" && kind != "circle" && kind != "poly" && kind != "textbox" )
            {
                aErr = "fill is for a rect, circle, poly or text box";
                return;
            }

            static_cast<SCH_SHAPE*>( aItem )->SetFillMode( aSpec.fill() ? FILL_T::FILLED_SHAPE : FILL_T::NO_FILL );
        }

        if( aSpec.by_size() == 2 )
            aItem->Move( VECTOR2I( iu( aSpec.by( 0 ) ), iu( aSpec.by( 1 ) ) ) );
        else if( aSpec.by_size() )
            aErr = "by is [dx, dy] mm";
    };

    std::set<SCH_ITEM*>                               touched;
    std::vector<std::pair<const NOTE*, const SchTextSpec*>> edits;
    std::vector<std::pair<const NOTE*, VECTOR2I>>     moves;
    std::vector<const NOTE*>                          removes;

    auto claim = [&]( const NOTE* aNote ) -> std::string
    {
        return touched.insert( aNote->item ).second ? "" : "the " + noteKind( aNote->item ) + " " + noteId( aNote->item ) + " is named twice in one call";
    };

    for( const SchTextSpec& s : req.edit() )
    {
        std::string why;

        if( const NOTE* n = find( s, why ) )
        {
            if( std::string twice = claim( n ); !twice.empty() )
                return bad( twice );

            // checked on a copy: a bad value changes nothing
            std::unique_ptr<SCH_ITEM> copy( static_cast<SCH_ITEM*>( n->item->Clone() ) );
            apply( copy.get(), s, false, why );

            if( !why.empty() )
                return bad( noteId( n->item ) + ": " + why );

            edits.emplace_back( n, &s );
        }
        else
        {
            out.add_missing( why );
        }
    }

    for( const SchTextSpec& s : req.remove() )
    {
        std::string why;

        if( const NOTE* n = find( s, why ) )
        {
            if( std::string twice = claim( n ); !twice.empty() )
                return bad( twice );

            removes.push_back( n );
        }
        else
        {
            out.add_missing( why );
        }
    }

    if( !req.move_by().empty() || req.remove_selected() )
    {
        if( !req.move_by().empty() && req.remove_selected() )
            return bad( "move_by or remove_selected, not both" );

        if( !area && kinds.empty() )
            return bad( "which items: area [x0, y0, x1, y1] and / or kinds (and sheet); everything wholly inside is chosen" );

        if( !req.move_by().empty() && req.move_by_size() != 2 )
            return bad( "move_by is [dx, dy] mm" );

        int count = 0;

        for( const NOTE& n : notes )
        {
            if( !selected( n.item ) )
                continue;

            if( std::string twice = claim( &n ); !twice.empty() )
                return bad( twice + " (in the selection too)" );

            if( req.remove_selected() )
                removes.push_back( &n );
            else
                moves.emplace_back( &n, VECTOR2I( iu( req.move_by( 0 ) ), iu( req.move_by( 1 ) ) ) );

            count++;
        }

        if( !count )
            out.add_notes( "nothing is wholly inside the selection" );
        else if( !req.move_by().empty() )
            out.set_moved( count );
    }

    // new items, on the sheet asked (default the root)
    SCH_SCREEN* target = only ? only->LastScreen() : schematic()->Hierarchy().front().LastScreen();
    std::string targetPath = only ? str( only->PathHumanReadable() ) : std::string( "/" );
    std::vector<std::unique_ptr<SCH_ITEM>> made;

    for( int i = 0; i < req.add_size(); ++i )
    {
        const SchTextSpec& s = req.add( i );
        std::string        kind = s.kind().empty() ? ( s.has_text() && s.points_size() == 2 ? "text" : "" ) : s.kind();
        std::unique_ptr<SCH_ITEM> item;

        if( kind == "text" )
        {
            // as the editor puts a text down: left justified, reading from where it is placed
            item = std::make_unique<SCH_TEXT>( VECTOR2I( 0, 0 ), wxEmptyString, LAYER_NOTES );
            static_cast<SCH_TEXT*>( item.get() )->SetHorizJustify( GR_TEXT_H_ALIGN_LEFT );
        }
        else if( kind == "textbox" )
            item = std::make_unique<SCH_TEXTBOX>( LAYER_NOTES, 0, FILL_T::NO_FILL, wxEmptyString );
        else if( kind == "rect" )
            item = std::make_unique<SCH_SHAPE>( SHAPE_T::RECTANGLE, LAYER_NOTES );
        else if( kind == "circle" )
            item = std::make_unique<SCH_SHAPE>( SHAPE_T::CIRCLE, LAYER_NOTES );
        else if( kind == "arc" )
            item = std::make_unique<SCH_SHAPE>( SHAPE_T::ARC, LAYER_NOTES );
        else if( kind == "poly" )
            item = std::make_unique<SCH_SHAPE>( SHAPE_T::POLY, LAYER_NOTES );
        else if( kind == "line" )
            item = std::make_unique<SCH_LINE>( VECTOR2I( 0, 0 ), LAYER_NOTES );
        else
            return bad( "add " + std::to_string( i + 1 ) + ": kind is text, textbox, rect, circle, arc, poly or line" );

        if( s.by_size() )
            return bad( "add " + std::to_string( i + 1 ) + ": points place it (by is for edit)" );

        std::string err;
        apply( item.get(), s, true, err );

        if( !err.empty() )
            return bad( "add " + std::to_string( i + 1 ) + " (" + kind + "): " + err );

        made.push_back( std::move( item ) );
    }

    if( made.empty() && edits.empty() && moves.empty() && removes.empty() )
        return out;

    kicadd::KICADD_SCH_COMMIT commit( m_context->GetToolManager() );
    std::set<SCH_SCREEN*>     screens;
    std::vector<std::pair<SCH_ITEM*, std::string>> shown;   // to describe after

    for( const NOTE* n : removes )
    {
        out.add_removed( noteId( n->item ) + " " + noteKind( n->item )
                         + ( n->item->Type() == SCH_TEXT_T ? " \"" + str( static_cast<SCH_TEXT*>( n->item )->GetText() ) + "\"" : "" ) );
        commit.Remove( n->item, n->place->screen );
        screens.insert( n->place->screen );
    }

    for( auto& [n, s] : edits )
    {
        std::string ignored;
        commit.Modify( n->item, n->place->screen );
        apply( n->item, *s, false, ignored );
        screens.insert( n->place->screen );
        shown.emplace_back( n->item, n->place->path );
    }

    for( auto& [n, d] : moves )
    {
        commit.Modify( n->item, n->place->screen );
        n->item->Move( d );
        screens.insert( n->place->screen );
        shown.emplace_back( n->item, n->place->path );
    }

    for( std::unique_ptr<SCH_ITEM>& item : made )
    {
        shown.emplace_back( item.get(), targetPath );
        commit.Add( item.release(), target );
        screens.insert( target );
    }

    std::string label;

    if( !made.empty() )
        label += std::to_string( made.size() ) + " added";

    if( !edits.empty() )
        label += ( label.empty() ? "" : ", " ) + std::to_string( edits.size() ) + " changed";

    if( !moves.empty() )
        label += ( label.empty() ? "" : ", " ) + std::to_string( moves.size() ) + " moved";

    if( !removes.empty() )
        label += ( label.empty() ? "" : ", " ) + std::to_string( removes.size() ) + " removed";

    out.set_history_label( "schematic notes: " + label );
    pushRecorded( commit, wx( out.history_label() ) );
    announce( wxS( "Agent: " ) + wx( out.history_label() ) );

    for( auto& [item, path] : shown )
        describeNote( item, path, out.add_items() );

    for( SCH_SCREEN* screen : screens )
    {
        if( std::string shared = sharedNote( schematic()->Hierarchy(), screen ); !shared.empty() )
            out.add_notes( shared );
    }

    return out;
}
