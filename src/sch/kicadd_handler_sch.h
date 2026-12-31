/*
 * KiCadD M5a: schematic generation for agents (proto/kicadd/schematic.proto).
 *
 * Registered next to KiCad's API_HANDLER_SCH on the same SCH_CONTEXT: headless (api-server,
 * eeschema's HandleApiOpenDocument) and in the Schematic Editor (desktop co-pilot: the agent's
 * edits are the editor's commits, on its undo list and canvas; refused while the user is in a
 * tool). Parts come from a library or an LCSC number; pins are
 * connected by a wire stub and a net label, so the agent names every net and never routes.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#pragma once

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <api/api_handler.h>
#include <lib_id.h>
#include <lib_symbol.h>
#include <sch_label.h>
#include <kicadd/schematic.pb.h>
#include "sch/kicadd_sch_history.h"

class SCH_CONTEXT;
class SCH_COMMIT;
class SCH_EDIT_FRAME;
class wxString;
class SCH_PIN;
class SCH_ITEM;
class SCH_SCREEN;
class SCH_LINE;
class SCH_SHEET;
class SCH_SHEET_PATH;
class SCH_SYMBOL;
class SCHEMATIC;
class SCH_REFERENCE_LIST;
class SCH_RENDER_SETTINGS;

namespace kicadd
{
/// Render settings as kicad-cli sch export sets them up (the default theme, the schematic's
/// line widths and text ratios): sch_render and sch_export_pdf.
void InitSchRenderSettings( SCH_RENDER_SETTINGS& aRender, SCHEMATIC& aSch );
}


class KICADD_HANDLER_SCH : public API_HANDLER
{
public:
    explicit KICADD_HANDLER_SCH( std::shared_ptr<SCH_CONTEXT> aContext );
    ~KICADD_HANDLER_SCH() override;

    /// One placed pin: the symbol instance it belongs to, its sheet and screen.
    struct PIN_AT;

private:
    SCHEMATIC* schematic() const;

    HANDLER_RESULT<kicadd::schematic::SchSummary>
    handleGetSummary( const HANDLER_CONTEXT<kicadd::schematic::GetSchSummary>& aCtx );

    HANDLER_RESULT<kicadd::schematic::SchPartResponse>
    handleAddPart( const HANDLER_CONTEXT<kicadd::schematic::SchAddPart>& aCtx );

    HANDLER_RESULT<kicadd::schematic::SchPartResponse>
    handleGetPart( const HANDLER_CONTEXT<kicadd::schematic::SchGetPart>& aCtx );

    HANDLER_RESULT<kicadd::schematic::SchConnectResponse>
    handleConnect( const HANDLER_CONTEXT<kicadd::schematic::SchConnect>& aCtx );

    /// One sch_connect, all or none (handleConnect's body; partial calls it on halves).
    HANDLER_RESULT<kicadd::schematic::SchConnectResponse> connectAll( const kicadd::schematic::SchConnect& aReq );

    HANDLER_RESULT<kicadd::schematic::SchConnectResponse>
    handleDisconnect( const HANDLER_CONTEXT<kicadd::schematic::SchDisconnect>& aCtx );

    HANDLER_RESULT<kicadd::schematic::SchNetlist>
    handleGetNetlist( const HANDLER_CONTEXT<kicadd::schematic::GetSchNetlist>& aCtx );

    HANDLER_RESULT<kicadd::schematic::SchConnectResponse>
    handleDeleteParts( const HANDLER_CONTEXT<kicadd::schematic::SchDeleteParts>& aCtx );

    HANDLER_RESULT<kicadd::schematic::SchConnectResponse>
    handleSave( const HANDLER_CONTEXT<kicadd::schematic::SchSave>& aCtx );

    HANDLER_RESULT<kicadd::schematic::SchNetlistText>
    handleNetlistText( const HANDLER_CONTEXT<kicadd::schematic::GetSchNetlistText>& aCtx );

    HANDLER_RESULT<kicadd::schematic::SchTitleBlockResponse>
    handleTitleBlock( const HANDLER_CONTEXT<kicadd::schematic::SchTitleBlock>& aCtx );

    /// sch_move of a hierarchical sheet's symbol (its pins' wires, labels and flags go along)
    HANDLER_RESULT<kicadd::schematic::SchPartResponse> moveSheet( const kicadd::schematic::SchMove& aReq );

    HANDLER_RESULT<kicadd::schematic::SchSheetResponse>
    handleAddSheet( const HANDLER_CONTEXT<kicadd::schematic::SchAddSheet>& aCtx );

    HANDLER_RESULT<kicadd::schematic::SchPartResponse>
    handleMove( const HANDLER_CONTEXT<kicadd::schematic::SchMove>& aCtx );

    HANDLER_RESULT<kicadd::schematic::SchWireResponse>
    handleWire( const HANDLER_CONTEXT<kicadd::schematic::SchWire>& aCtx );

    HANDLER_RESULT<kicadd::schematic::SchTextResponse>
    handleText( const HANDLER_CONTEXT<kicadd::schematic::SchText>& aCtx );

    /// beta.23: a group of wires, labels and power symbols that reaches no part's pin, sheet pin
    /// or hierarchical label (global labels: said in global, the caller keeps those)
    struct ISLAND
    {
        std::vector<SCH_ITEM*> members;
        int                    powers = 0, wires = 0, labels = 0;
        std::string            global;   ///< its global labels' names
        std::string            drives;   ///< its power symbols with a power-output pin (PWR_FLAG): it drives the net for ERC
        std::string            what;     ///< "at (x, y): 1 power symbol(s), 2 wire(s) (GND)"
    };

    void islands( const SCH_SHEET_PATH& aSheet, std::vector<ISLAND>& aOut );

    HANDLER_RESULT<kicadd::schematic::SchCreateSymbolResponse>
    handleCreateSymbol( const HANDLER_CONTEXT<kicadd::schematic::SchCreateSymbol>& aCtx );

    HANDLER_RESULT<kicadd::schematic::SchHistoryResponse>
    handleUndo( const HANDLER_CONTEXT<kicadd::schematic::SchUndo>& aCtx );

    HANDLER_RESULT<kicadd::schematic::SchConnectResponse>
    handleSetFields( const HANDLER_CONTEXT<kicadd::schematic::SchSetFields>& aCtx );

    HANDLER_RESULT<kicadd::schematic::SchAuditResponse>
    handleAudit( const HANDLER_CONTEXT<kicadd::schematic::SchAudit>& aCtx );

    HANDLER_RESULT<kicadd::schematic::SchErcResponse>
    handleRunErc( const HANDLER_CONTEXT<kicadd::schematic::SchRunErc>& aCtx );

    HANDLER_RESULT<kicadd::schematic::RegisterLibraryResponse>
    handleRegisterLibrary( const HANDLER_CONTEXT<kicadd::schematic::RegisterLibrary>& aCtx );

    HANDLER_RESULT<kicadd::schematic::SchRenderResponse>
    handleRender( const HANDLER_CONTEXT<kicadd::schematic::SchRender>& aCtx );

    HANDLER_RESULT<kicadd::schematic::SchSvgResponse>
    handleSheetSvg( const HANDLER_CONTEXT<kicadd::schematic::SchSheetSvg>& aCtx );

    HANDLER_RESULT<kicadd::schematic::SchExportPdfResponse>
    handleExportPdf( const HANDLER_CONTEXT<kicadd::schematic::SchExportPdf>& aCtx );

    HANDLER_RESULT<kicadd::schematic::SchAnnotateResponse>
    handleAnnotate( const HANDLER_CONTEXT<kicadd::schematic::SchAnnotate>& aCtx );

    HANDLER_RESULT<kicadd::schematic::SchSimRegionResponse>
    handleSimRegion( const HANDLER_CONTEXT<kicadd::schematic::SchSimRegion>& aCtx );

    /// A power symbol for net @a aNet ("GND", "+3V3"): the project's power library if it has
    /// one, else made here (KiCadD ships no libraries), a ground or a supply shape, and kept in
    /// the project's library "kicadd" (aId "kicadd:GND").
    const LIB_SYMBOL* powerSymbol( const std::string& aNet, LIB_ID& aId );

    /// The one of the project's kicadd.kicad_sym, written there when it has none; null when it
    /// cannot be (a read-only project, another library named kicadd).
    const LIB_SYMBOL* projectPowerSymbol( const std::string& aNet, LIB_ID& aId );

    /// Draw it: @a aName is the symbol's name, its Value and pin the net.
    const LIB_SYMBOL* madePowerSymbol( const std::string& aNet, const std::string& aName );

    /// A power symbol instance for @a aNet with its pin at @a aPos, pointing along @a aOut
    /// (away from what it connects to), annotated #PWRnn against @a aPowerRefs (the power
    /// symbols there are, plus those added in this commit). Not yet on the screen.
    SCH_SYMBOL* newPowerSymbol( const std::string& aNet, const VECTOR2I& aPos, const VECTOR2I& aOut,
                                const SCH_SHEET_PATH& aSheet, SCH_REFERENCE_LIST& aPowerRefs );

    /// Sheet symbols named @a aName (or with that path), with the path of the sheet they sit on.
    std::vector<std::pair<SCH_SHEET*, SCH_SHEET_PATH>> findSheetSymbols( const std::string& aName );

    /// The sheet path for a name ("Power") or a path ("/Power/"); "" or "/" is the root.
    std::optional<SCH_SHEET_PATH> findSheet( const std::string& aNameOrPath, std::string& aError );

    void packSheet( SCH_SHEET* aSheet, const SCH_SHEET_PATH& aParent, kicadd::schematic::SchSheet& aOut );

    /// A sheet pin for a port: inputs on the left, the rest on the right; grows the sheet.
    void addSheetPin( SCH_SHEET* aSheet, const wxString& aName, LABEL_FLAG_SHAPE aShape );

    /// Sheets were added or removed: the hierarchy (and the editor's navigator) again.
    void hierarchyChanged();

    static std::string shapeName( LABEL_FLAG_SHAPE aShape );

    /// Symbols (all units) carrying @a aRef, with their sheet.
    std::vector<std::pair<SCH_SYMBOL*, SCH_SHEET_PATH>> findSymbols( const std::string& aRef );

    /// The pin @a aPin ("3" or a unique name) of part @a aRef.
    bool findPin( const std::string& aRef, const std::string& aPin, PIN_AT& aOut, std::string& aError );

    /// Remove what connects a pin (stub wires with their labels, labels, no-connect flags).
    int disconnectPin( const PIN_AT& aPin, SCH_COMMIT& aCommit );

    /// aSeed's wire run (through bends, up to pins / junctions / labels / branches) into aGone,
    /// with the labels, power symbols and junctions at its ends that are left on nothing
    /// (aKeep: an end not to clean up, the pin being disconnected).
    void removeWireRun( SCH_SCREEN* aScreen, SCH_LINE* aSeed, const VECTOR2I* aKeep, std::set<SCH_ITEM*>& aGone );

    /// Net name of a placed pin after a connectivity rebuild ("" when on no net).
    std::string pinNet( SCH_ITEM* aPin, const SCH_SHEET_PATH& aSheet );

    /// Every part pin's net ("REF.PIN" -> net, "" when on none), after a connectivity rebuild:
    /// taken before and after an edit to see what it connected or cut.
    /// aTwin: for pins in a sheet file used more than once, "REF.PIN" -> one id for the same pin
    /// in every instance.
    std::map<std::string, std::string> pinNets( std::map<std::string, std::string>* aTwin = nullptr );

    /// What changed between two pinNets(): "U6.3: (none) -> USB5_N" lines. aNew: pins that
    /// were not there before (a part just added) are listed when they landed on a net.
    /// aTwin (from pinNets): a change made in every instance of a shared sheet is one line.
    static std::vector<std::string> netChanges( const std::map<std::string, std::string>& aBefore,
                                                const std::map<std::string, std::string>& aAfter, bool aNew,
                                                const std::map<std::string, std::string>* aTwin = nullptr );

    /// Take back the edit pushRecorded() just recorded (a refused move), leaving aRedo as the
    /// redo list (the one pushRecorded() cleared).
    void dropLastEdit( std::vector<kicadd::SCH_EDIT>&& aRedo );

    void packSymbol( SCH_SYMBOL* aSymbol, const SCH_SHEET_PATH& aSheet, bool aWithPins,
                     kicadd::schematic::SchSymbol& aOut );

    void rebuildConnectivity();

    /// The Schematic Editor this handler works in (desktop co-pilot), null when headless.
    SCH_EDIT_FRAME* editor() const;

    /// The editor is in an interactive tool: refuse edits (AS_BUSY).
    std::optional<ApiResponseStatus> busy() const;

    /// sch_save: refused when a sheet file changed on disk since KiCad read or wrote it
    std::optional<ApiResponseStatus> changedOnDisk( bool aOverwrite );
    std::vector<std::string> filesChangedOnDisk();

    /// Name the agent's edit in the status bar and repaint (desktop).
    void announce( const wxString& aWhat ) const;

    /// Push an agent edit and record it in the agent's history (sch_undo / sch_redo); false
    /// when it changed nothing (not recorded).
    bool pushRecorded( kicadd::KICADD_SCH_COMMIT& aCommit, const wxString& aWhat );

    /// Apply a history entry backwards (undo) or forwards (redo) in a new commit.
    void applyEdit( const kicadd::SCH_EDIT& aEdit, bool aUndo, kicadd::schematic::SchHistoryResponse& aOut );

    std::shared_ptr<SCH_CONTEXT> m_context;

    std::vector<kicadd::SCH_EDIT> m_undo, m_redo;

    /// Power symbols made here (the instances copy them): "name=net" as drawn, "kicadd:net" as
    /// the project's library has it
    std::map<std::string, std::unique_ptr<LIB_SYMBOL>> m_powerSymbols;
};
