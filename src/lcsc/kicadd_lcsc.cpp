/*
 * KiCadD M4a: LCSC part number -> KiCad footprint, on demand. See kicadd_lcsc.h.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include "lcsc/kicadd_lcsc.h"
#include "lcsc/kicadd_parts.h"
#include "common/kicadd_libtable.h"
#include "pcb/kicadd_fpgen.h"

#include "kicadd/board.pb.h"

#include <board.h>
#include <footprint.h>
#include <pad.h>
#include <pcb_field.h>
#include <pcb_group.h>
#include <pcb_shape.h>
#include <pcb_text.h>
#include <zone.h>
#include <geometry/shape_poly_set.h>
#include <geometry/seg.h>
#include <paths.h>
#include <pgm_base.h>
#include <project.h>
#include <project_pcb.h>
#include <footprint_library_adapter.h>
#include <kicad_curl/kicad_curl.h>
#include <kicad_curl/kicad_curl_easy.h>
#include <libraries/library_manager.h>
#include <libraries/library_table.h>
#include <lib_id.h>
#include <pcb_io/easyeda/pcb_io_easyeda_plugin.h>
#include <pcb_io/kicad_sexpr/pcb_io_kicad_sexpr.h>
#include <ki_exception.h>
#include <kiway.h>
#include <kiface_ids.h>
#include <kiface_services.h>

#include <json_common.h>   // not <nlohmann/json.hpp>: kicommon exports basic_json (LNK2005 without PCH)

#include <wx/datetime.h>
#include <wx/dir.h>
#include <wx/ffile.h>
#include <wx/filename.h>
#include <wx/utils.h>

#include <cctype>
#include <deque>
#include <mutex>
#include <set>
#include <cstdlib>
#include <chrono>
#include <cmath>
#include <thread>
#include <regex>
#include <functional>
#include <algorithm>

using json = nlohmann::json;

namespace kicadd::lcsc
{

namespace
{

const char* API_URL = "https://easyeda.com/api/products/%s/components?version=6.4.19.5";
const char* USER_AGENT = "KiCadD/0.1 (+https://github.com/Brandon-git-hub/KiCadD)";


wxString cacheDir()
{
    wxString dir;

    if( !wxGetEnv( wxS( "KICADD_LCSC_CACHE" ), &dir ) || dir.IsEmpty() )
    {
        wxFileName fn( PATHS::GetUserCachePath(), wxEmptyString );
        fn.AppendDir( wxS( "kicadd" ) );
        fn.AppendDir( wxS( "lcsc" ) );
        dir = fn.GetPath();
    }

    if( !wxFileName::DirExists( dir ) )
        wxFileName::Mkdir( dir, wxS_DIR_DEFAULT, wxPATH_MKDIR_FULL );

    return dir;
}


bool readFile( const wxString& aPath, std::string& aOut )
{
    wxFFile f( aPath, wxS( "rb" ) );

    if( !f.IsOpened() )
        return false;

    aOut.resize( static_cast<size_t>( f.Length() ) );
    return f.Read( aOut.data(), aOut.size() ) == aOut.size();
}


bool writeFile( const wxString& aPath, const std::string& aData )
{
    // write next to it and rename, so a reader never sees half a file
    wxString tmp = aPath + wxS( ".part" );

    {
        wxFFile f( tmp, wxS( "wb" ) );

        if( !f.IsOpened() || !f.Write( aData.data(), aData.size() ) )
            return false;
    }

    return wxRenameFile( tmp, aPath, true );
}


// easyeda.com's part data (not its 3D models, another host) is refused with HTTP 403 after about 17
// requests, 1.5 s or 4 s apart alike, and answers again some 2 minutes later: not asked meanwhile,
// each try would only be refused too.
std::mutex                                         g_partsLock;
std::deque<std::chrono::steady_clock::time_point>  g_partRequests;   ///< of the last 3 minutes
std::chrono::steady_clock::time_point              g_refusedUntil;   ///< default: not refused


int retrySeconds()
{
    wxString s;
    long     v = 0;
    return wxGetEnv( wxS( "KICADD_LCSC_RETRY_S" ), &s ) && s.ToLong( &v ) && v > 0 ? (int) v : 120;   // (tests)
}


/// Seconds until easyeda.com is asked again, 0 when it may be now.
int refusedFor()
{
    std::lock_guard<std::mutex> lock( g_partsLock );
    const auto left = g_refusedUntil - std::chrono::steady_clock::now();
    return left.count() <= 0 ? 0 : (int) std::chrono::duration_cast<std::chrono::seconds>( left ).count() + 1;
}


std::string refusedText( int aSeconds )
{
    return "easyeda.com refuses part requests now (its rate limit: about 17 parts in a few minutes); asked again from "
           + ( wxDateTime::Now() + wxTimeSpan::Seconds( aSeconds ) ).Format( wxS( "%H:%M:%S" ) ).ToStdString() + ", in "
           + std::to_string( aSeconds ) + " s, not before";
}


bool httpGet( const std::string& aUrl, std::string& aBody, std::string& aError, bool aPart = false )
{
    // keep at least MIN_GAP between requests
    using clock = std::chrono::steady_clock;

    if( aPart )
    {
        if( int left = refusedFor() )
        {
            aError = refusedText( left ) + ". Parts already fetched keep working from the cache";
            return false;
        }

        std::lock_guard<std::mutex> lock( g_partsLock );
        g_partRequests.push_back( clock::now() );
    }

    constexpr auto            MIN_GAP = std::chrono::milliseconds( 1500 );
    static clock::time_point  last;

    if( auto wait = last + MIN_GAP - clock::now(); last != clock::time_point() && wait.count() > 0 )
        std::this_thread::sleep_for( wait );

    last = clock::now();

    KICAD_CURL_EASY curl;
    curl.SetUserAgent( USER_AGENT );
    curl.SetFollowRedirects( true );
    curl.SetConnectTimeout( 10 );
    curl.SetTimeout( 30 );
    curl.SetHeader( "Accept", "application/json" );

    if( !curl.SetURL( aUrl ) )
    {
        aError = "bad URL " + aUrl;
        return false;
    }

    if( int rc = curl.Perform(); rc != CURLE_OK )
    {
        aError = curl.GetErrorText( rc );
        return false;
    }

    if( int status = curl.GetResponseStatusCode(); status != 200 )
    {
        aError = "HTTP " + std::to_string( status );

        if( status == 403 || status == 429 )
        {
            if( aPart )
            {
                std::lock_guard<std::mutex> lock( g_partsLock );
                g_refusedUntil = clock::now() + std::chrono::seconds( retrySeconds() );
            }

            aError += " (" + refusedText( retrySeconds() ) + ". Parts already fetched keep working from the cache)";
        }

        return false;
    }

    aBody = curl.GetBuffer();
    return true;
}


std::string str( const json& aObj, const char* aKey )
{
    auto it = aObj.find( aKey );
    return it != aObj.end() && it->is_string() ? it->get<std::string>() : std::string();
}


/// Make the importer's output fit a KiCad library footprint:
///  * solid regions come in as footprint zones; on paste / mask (EasyEDA's own stencil and
///    mask openings) they become filled shapes, which every fab output plots
///  * the component-shape (99) layer becomes the F.Fab body outline, polarity (101) a filled
///    F.Fab mark; lead shapes (100) and unmapped layers go
///  * the courtyard covers pads and body; no STEP model is referenced (no OpenCASCADE here)
void tidy( FOOTPRINT& aFp )
{
    std::vector<ZONE*> zones( aFp.Zones().begin(), aFp.Zones().end() );

    for( ZONE* zone : zones )
    {
        PCB_LAYER_ID layer = zone->GetFirstLayer();
        bool         keep = layer == F_Paste || layer == B_Paste || layer == F_Mask || layer == B_Mask
                    || layer == User_3 || layer == User_5;

        if( keep && zone->Outline() && zone->Outline()->OutlineCount() > 0 )
        {
            PCB_SHAPE* shape = new PCB_SHAPE( &aFp, SHAPE_T::POLY );
            shape->SetPolyShape( *zone->Outline() );
            shape->SetLayer( layer == User_3 || layer == User_5 ? F_Fab : layer );
            shape->SetFilled( layer != User_3 );
            shape->SetWidth( layer == User_3 ? pcbIUScale.mmToIU( 0.1 ) : 0 );
            aFp.Add( shape, ADD_MODE::APPEND );
        }

        if( EDA_GROUP* group = zone->GetParentGroup() )
            group->RemoveItem( zone );

        aFp.Remove( zone );
        delete zone;
    }

    std::vector<BOARD_ITEM*> drop;

    // An edge connector's footprint (an edge-launch SMA) draws where the board edge goes on the
    // board outline layer: on a board that line is part of the outline and breaks it. Moved to
    // Dwgs.User with a "PCB Edge" text, as KiCad's own library marks it (auto_place's edge rules
    // and audit's mouth read it there).
    {
        PCB_SHAPE* longest = nullptr;

        for( BOARD_ITEM* item : aFp.GraphicalItems() )
        {
            if( item->GetLayer() != Edge_Cuts )
                continue;

            item->SetLayer( Dwgs_User );
            PCB_SHAPE* s = dynamic_cast<PCB_SHAPE*>( item );

            if( s && s->GetShape() == SHAPE_T::SEGMENT
                && ( !longest || s->GetLength() > longest->GetLength() ) )
                longest = s;
        }

        if( longest )
        {
            PCB_TEXT* t = new PCB_TEXT( &aFp );
            t->SetText( wxS( "PCB Edge" ) );
            t->SetLayer( Dwgs_User );
            t->SetTextSize( VECTOR2I( pcbIUScale.mmToIU( 0.5 ), pcbIUScale.mmToIU( 0.5 ) ) );
            t->SetTextThickness( pcbIUScale.mmToIU( 0.08 ) );
            t->SetPosition( ( longest->GetStart() + longest->GetEnd() ) / 2 );
            const VECTOR2I d = longest->GetEnd() - longest->GetStart();
            t->SetTextAngle( std::abs( d.x ) >= std::abs( d.y ) ? ANGLE_0 : ANGLE_90 );
            aFp.Add( t, ADD_MODE::APPEND );
        }
    }

    for( BOARD_ITEM* item : aFp.GraphicalItems() )
    {
        PCB_LAYER_ID layer = item->GetLayer();

        if( layer == User_3 || layer == User_5 )
            item->SetLayer( F_Fab );
        else if( layer == User_4 || layer == User_1 || layer == F_CrtYd )
            drop.push_back( item );
    }

    for( BOARD_ITEM* item : drop )
    {
        if( EDA_GROUP* group = item->GetParentGroup() )
            group->RemoveItem( item );

        aFp.Remove( item );
        delete item;
    }

    // Groups the importer made for SVG nodes, now empty or not needed in a library part.
    std::vector<PCB_GROUP*> groups( aFp.Groups().begin(), aFp.Groups().end() );

    for( PCB_GROUP* group : groups )
    {
        for( EDA_ITEM* member : group->GetItems() )
            static_cast<BOARD_ITEM*>( member )->SetParentGroup( nullptr );

        group->RemoveAll();
        aFp.Remove( group );
        delete group;
    }

    // EasyEDA marks pads whose stencil opening is drawn separately (the paste regions above)
    // with a -100 mm paste margin; KiCad DRC calls that questionable. Same result, cleanly:
    // those pads have no paste layer, the paste shapes are the stencil.
    for( PAD* pad : aFp.Pads() )
    {
        std::optional<int> margin = pad->GetLocalSolderPasteMargin();

        if( margin && *margin < -pcbIUScale.mmToIU( 10 ) )
        {
            pad->SetLocalSolderPasteMargin( std::nullopt );
            LSET layers = pad->GetLayerSet();
            layers.reset( F_Paste );
            layers.reset( B_Paste );
            pad->SetLayerSet( layers );
        }
    }

    aFp.Models().clear();

    BOX2I box = aFp.GetLayerBoundingBox( LSET( { F_Cu, B_Cu, F_Paste, B_Paste, F_Mask, B_Mask, F_Fab } ) );

    for( PAD* pad : aFp.Pads() )
        box.Merge( pad->GetBoundingBox() );

    if( box.GetWidth() > 0 && box.GetHeight() > 0 )
    {
        const int grid = pcbIUScale.mmToIU( 0.01 );
        box.Inflate( pcbIUScale.mmToIU( 0.25 ) );

        auto down = [&]( int v ) { return static_cast<int>( std::floor( double( v ) / grid ) * grid ); };
        auto up = [&]( int v ) { return static_cast<int>( std::ceil( double( v ) / grid ) * grid ); };

        PCB_SHAPE* crtyd = new PCB_SHAPE( &aFp, SHAPE_T::RECTANGLE );
        crtyd->SetLayer( F_CrtYd );
        crtyd->SetWidth( pcbIUScale.mmToIU( 0.05 ) );
        crtyd->SetStart( VECTOR2I( down( box.GetLeft() ), down( box.GetTop() ) ) );
        crtyd->SetEnd( VECTOR2I( up( box.GetRight() ), up( box.GetBottom() ) ) );
        aFp.Add( crtyd, ADD_MODE::APPEND );
    }

    aFp.AutoPositionFields();
}


void setField( FOOTPRINT& aFp, const wxString& aName, const wxString& aValue )
{
    PCB_FIELD* field = aFp.GetField( aName );

    if( !field )
    {
        field = new PCB_FIELD( &aFp, FIELD_T::USER, aName );
        field->SetLayer( F_Fab );
        field->SetVisible( false );
        field->SetFPRelativePosition( VECTOR2I( 0, 0 ) );
        aFp.Add( field );
    }

    field->SetText( aValue );
}


/// The footprint's 3D node (layer 19, an "outline3D" SVGNODE): the model's uuid and where
/// EasyEDA puts it: on the centre of the node's outline (its c_origin is not always in the
/// footprint's frame), turned by c_rotation z, its bottom at z. EasyEDA units are 10 mil.
void modelNode( const json& aDataStr, PART& aPart )
{
    constexpr double UNIT = 0.254;   // mm
    const json       head = aDataStr.value( "head", json::object() );
    const json       shapes = aDataStr.value( "shape", json::array() );

    auto number = []( const json& aV )
    {
        return aV.is_number() ? aV.get<double>() : aV.is_string() ? std::atof( aV.get<std::string>().c_str() ) : 0.0;
    };

    const double hx = number( head.value( "x", json( 0 ) ) ), hy = number( head.value( "y", json( 0 ) ) );

    for( const json& shape : shapes )
    {
        if( !shape.is_string() )
            continue;

        const std::string& text = shape.get_ref<const std::string&>();

        if( text.rfind( "SVGNODE~", 0 ) != 0 )
            continue;

        json node = json::parse( text.substr( 8 ), nullptr, false );

        if( node.is_discarded() || !node.is_object() || node.value( "layerid", std::string() ) != "19" )
            continue;

        const json attrs = node.value( "attrs", json::object() );

        if( attrs.value( "c_etype", std::string() ) != "outline3D" )
            continue;

        std::string uuid = attrs.value( "uuid", std::string() );

        if( uuid.empty() || uuid.size() > 64
            || !std::all_of( uuid.begin(), uuid.end(), []( char c ) { return std::isxdigit( (unsigned char) c ); } ) )
            return;

        // the outline's box: every number pair in its points / path
        double lo[2] = { 1e18, 1e18 }, hi[2] = { -1e18, -1e18 };
        int    n = 0;

        std::function<void( const json& )> walk = [&]( const json& aNode )
        {
            const json a = aNode.value( "attrs", json::object() );

            for( const char* key : { "points", "d" } )
            {
                static const std::regex num( R"(-?\d+(?:\.\d+)?)" );
                const std::string       v = a.value( key, std::string() );
                int                     k = 0;

                for( auto it = std::sregex_iterator( v.begin(), v.end(), num ); it != std::sregex_iterator(); ++it, ++k )
                {
                    const double x = std::atof( it->str().c_str() );
                    lo[k % 2] = std::min( lo[k % 2], x );
                    hi[k % 2] = std::max( hi[k % 2], x );
                    n++;
                }
            }

            for( const json& child : aNode.value( "childNodes", json::array() ) )
            {
                if( child.is_object() )
                    walk( child );
            }
        };

        walk( node );

        double cx, cy;

        if( n >= 4 )
        {
            cx = ( lo[0] + hi[0] ) / 2;
            cy = ( lo[1] + hi[1] ) / 2;
        }
        else if( std::string o = attrs.value( "c_origin", std::string() ); o.find( ',' ) != std::string::npos )
        {
            cx = std::atof( o.c_str() );
            cy = std::atof( o.c_str() + o.find( ',' ) + 1 );
        }
        else
        {
            return;
        }

        aPart.modelUuid = uuid;
        aPart.modelPlace.x = ( cx - hx ) * UNIT;
        aPart.modelPlace.y = ( cy - hy ) * UNIT;
        aPart.modelPlace.z = number( attrs.value( "z", json( 0 ) ) ) * UNIT;

        if( std::string r = attrs.value( "c_rotation", std::string() ); std::count( r.begin(), r.end(), ',' ) == 2 )
            aPart.modelPlace.rotation = std::atof( r.c_str() + r.rfind( ',' ) + 1 );

        return;
    }
}


/// The 3D model: the OBJ from the cache or EasyEDA, converted, referenced by the footprint.
void attachModel( PART& aPart, bool aRefresh )
{
    if( aPart.modelUuid.empty() || !aPart.footprint )
    {
        aPart.modelNote = "no 3D model in the EasyEDA library";
        return;
    }

    wxFileName  cached( cacheDir(), wxS( "3d-" ) + wxString::FromUTF8( aPart.modelUuid ), wxS( "obj" ) );
    bool        offline = wxGetEnv( wxS( "KICADD_LCSC_OFFLINE" ), nullptr );
    std::string obj, err;

    if( cached.FileExists() && ( !aRefresh || offline ) && readFile( cached.GetFullPath(), obj ) )
    {
    }
    else if( offline )
    {
        aPart.modelNote = "3D model not in the cache (KICADD_LCSC_OFFLINE)";
        return;
    }
    else if( httpGet( "https://modules.easyeda.com/3dmodel/" + aPart.modelUuid, obj, err ) )
    {
        writeFile( cached.GetFullPath(), obj );
    }
    else if( !( cached.FileExists() && readFile( cached.GetFullPath(), obj ) ) )
    {
        aPart.modelNote = "3D model not fetched (" + err + "); fetch the part again later for it";
        return;
    }

    kicadd::obj2wrl::INFO info;

    if( !kicadd::obj2wrl::Convert( obj, aPart.modelPlace, aPart.wrl, info, err ) )
    {
        aPart.wrl.clear();
        aPart.modelNote = "3D model not usable: " + err;
        return;
    }

    FP_3DMODEL model;
    model.m_Filename = wxS( "${KIPRJMOD}/" ) + wxString::FromUTF8( MODEL_DIR ) + wxS( "/" )
                       + wxString::FromUTF8( aPart.package ) + wxS( ".wrl" );
    aPart.footprint->Models().clear();
    aPart.footprint->Models().push_back( model );

    char buf[200];
    std::snprintf( buf, sizeof( buf ), "3D model %s/%s.wrl (EasyEDA's, %.1f x %.1f x %.1f mm, %d triangles)", MODEL_DIR,
                   aPart.package.c_str(), info.size[0], info.size[1], info.size[2], info.faces );
    aPart.modelNote = buf;
}


/// Cut the silkscreen lines that run over a pad's mask opening (plus SILK_TRIM_GAP_MM and half the
/// line): EasyEDA draws outlines across the pads, which fabs clip anyway and DRC flags. Lines
/// only; other silk shapes over a pad are counted in aLeft.
constexpr double SILK_TRIM_GAP_MM = 0.05;

int trimSilk( FOOTPRINT& aFp, int& aLeft, int& aRemoved )
{
    int trimmed = 0;
    aLeft = 0;
    aRemoved = 0;

    for( PCB_LAYER_ID silk : { F_SilkS, B_SilkS } )
    {
        const PCB_LAYER_ID mask = silk == F_SilkS ? F_Mask : B_Mask;
        const PCB_LAYER_ID cu = silk == F_SilkS ? F_Cu : B_Cu;
        std::vector<PCB_SHAPE*> lines, others;

        for( BOARD_ITEM* item : aFp.GraphicalItems() )
        {
            if( item->Type() != PCB_SHAPE_T || item->GetLayer() != silk )
                continue;

            auto* sh = static_cast<PCB_SHAPE*>( item );
            ( sh->GetShape() == SHAPE_T::SEGMENT ? lines : others ).push_back( sh );
        }

        if( lines.empty() && others.empty() )
            continue;

        for( PCB_SHAPE* line : lines )
        {
            const int      half = line->GetWidth() / 2;
            SHAPE_POLY_SET keepOut;

            for( PAD* pad : aFp.Pads() )
            {
                if( !pad->IsOnLayer( mask ) && !pad->IsOnLayer( cu ) )
                    continue;

                const PCB_LAYER_ID onLayer = pad->IsOnLayer( cu ) ? cu : mask;
                const int gap = pcbIUScale.mmToIU( SILK_TRIM_GAP_MM ) + half
                                + std::max( 0, pad->GetSolderMaskExpansion( mask ) );
                pad->TransformShapeToPolygon( keepOut, onLayer, gap, pcbIUScale.mmToIU( 0.005 ), ERROR_OUTSIDE );
            }

            if( keepOut.IsEmpty() )
                continue;

            keepOut.Simplify();
            const SEG seg( line->GetStart(), line->GetEnd() );
            const double len = seg.Length();

            if( len <= 0 )
                continue;

            // cut points along the line, then keep the pieces whose middle is outside
            std::vector<double> at{ 0.0, 1.0 };

            for( auto it = keepOut.CIterateSegmentsWithHoles(); it; ++it )
            {
                if( OPT_VECTOR2I x = seg.Intersect( *it ) )
                    at.push_back( ( *x - seg.A ).EuclideanNorm() / len );
            }

            std::sort( at.begin(), at.end() );
            std::vector<std::tuple<VECTOR2I, VECTOR2I, bool>> keep;   // a piece, and whether it is between two cuts
            bool cut = false;

            for( size_t i = 0; i + 1 < at.size(); ++i )
            {
                if( at[i + 1] - at[i] < 1e-9 )
                    continue;

                auto pt = [&]( double t ) { return seg.A + VECTOR2I( KiROUND( ( seg.B.x - seg.A.x ) * t ),
                                                                     KiROUND( ( seg.B.y - seg.A.y ) * t ) ); };

                if( keepOut.Contains( pt( ( at[i] + at[i + 1] ) / 2 ) ) )
                    cut = true;
                else
                    keep.emplace_back( pt( at[i] ), pt( at[i + 1] ), at[i] > 0 && at[i + 1] < 1 );
            }

            if( !cut )
                continue;

            ++trimmed;
            bool kept = false;

            for( const auto& [a, b, between] : keep )
            {
                // a piece shorter than the line is wide is a dot, and a short one between two pads
                // (a line along a row of pins) a dash: dropped, the corners stay
                const double pieceLen = ( b - a ).EuclideanNorm();

                if( pieceLen <= line->GetWidth() || ( between && pieceLen < pcbIUScale.mmToIU( 0.5 ) ) )
                    continue;

                PCB_SHAPE* piece = static_cast<PCB_SHAPE*>( line->Duplicate( IGNORE_PARENT_GROUP ) );
                piece->SetStart( a );
                piece->SetEnd( b );
                aFp.Add( piece, ADD_MODE::APPEND );
                kept = true;
            }

            if( !kept )
                ++aRemoved;   // (beta.24: said as cut back)

            if( EDA_GROUP* group = line->GetParentGroup() )
                group->RemoveItem( line );

            aFp.Remove( line );
            delete line;
        }

        for( PCB_SHAPE* other : others )
        {
            for( PAD* pad : aFp.Pads() )
            {
                if( ( pad->IsOnLayer( mask ) || pad->IsOnLayer( cu ) )
                    && pad->GetEffectiveShape( pad->IsOnLayer( cu ) ? cu : mask )
                               ->Collide( other->GetEffectiveShape( silk ).get(), pcbIUScale.mmToIU( SILK_TRIM_GAP_MM ) ) )
                {
                    ++aLeft;
                    break;
                }
            }
        }
    }

    return trimmed;
}


bool convert( const json& aResult, const std::string& aLcsc, PART& aPart, std::string& aError, bool aTrimSilk )
{
    auto pkg = aResult.find( "packageDetail" );

    if( pkg == aResult.end() || !pkg->is_object() || !pkg->contains( "dataStr" ) )
    {
        aError = aLcsc + " has no footprint in the EasyEDA library";
        return false;
    }

    const json& dataStr = ( *pkg )["dataStr"];
    const json  head = dataStr.value( "head", json::object() );
    const json  cpara = head.value( "c_para", json::object() );

    aPart.title = str( aResult, "title" );
    aPart.package = str( cpara, "package" );

    if( aPart.package.empty() )
        aPart.package = str( *pkg, "title" );

    if( aPart.package.empty() )
    {
        aError = aLcsc + ": the footprint has no package name";
        return false;
    }

    // The datasheet: the footprint's "link" is the part its footprint was drawn for (footprints
    // are shared: SOT-23-6 of one part names another's page), so the symbol's own, else none
    // here; the LCSC product page of this very number takes over below when there is one
    if( auto sym = aResult.find( "dataStr" ); sym != aResult.end() && sym->is_object() )
    {
        json symPara = sym->value( "head", json::object() ).value( "c_para", json::object() );

        if( aPart.datasheet.empty() )
            aPart.datasheet = str( symPara, "link" );

        // A passive's value is what it is called on a schematic ("10k"), not its part number:
        // EasyEDA's "Value" parameter, as the LCSC symbol takes it (src/sch/kicadd_lcsc_sym.cpp)
        static const std::set<std::string> passives = { "R", "C", "L", "FB", "F", "Y", "X", "D", "LED",
                                                        "RN", "RV", "TH", "VR" };
        std::string prefix;

        for( char c : str( symPara, "pre" ) )
        {
            if( !std::isalpha( (unsigned char) c ) )
                break;

            prefix += (char) std::toupper( (unsigned char) c );
        }

        if( passives.count( prefix ) )
        {
            wxString v = wxString::FromUTF8( str( symPara, "Value" ) ).Strip( wxString::both );
            v.Replace( wxString::FromUTF8( "\xce\xa9" ), wxEmptyString );       // 10k + ohm -> 10k
            v.Replace( wxString::FromUTF8( "\xe2\x84\xa6" ), wxEmptyString );   // (ohm sign)
            aPart.value = v.ToStdString( wxConvUTF8 );
        }
    }

    aPart.description = str( aResult, "description" );

    if( auto l = aResult.find( "lcsc" ); l != aResult.end() && l->is_object() )
    {
        if( auto v = l->find( "stock" ); v != l->end() && v->is_number() )
            aPart.stock = v->get<long long>();

        if( auto v = l->find( "price" ); v != l->end() && v->is_number() )
            aPart.priceUsd = v->get<double>();

        if( auto v = l->find( "min" ); v != l->end() && v->is_number() )
            aPart.minQty = v->get<int>();

        aPart.url = str( *l, "url" );

        // the product page of the number asked for (it links the datasheet): better than a
        // symbol's link, which may also be another part's
        if( !aPart.url.empty() && str( *l, "number" ) == aLcsc )
            aPart.datasheet = aPart.url;
    }

    aPart.jlcSmt = aResult.value( "SMT", false ) && aResult.value( "jlcOnSale", 0 ) != 0;

    if( auto sym = aResult.find( "dataStr" ); sym != aResult.end() && sym->is_object() )
        aPart.jlcClass = str( sym->value( "head", json::object() ).value( "c_para", json::object() ),
                              "JLCPCB Part Class" );

    // The importer reads EasyEDA Standard documents from a file.
    wxFileName file( cacheDir(), wxString::FromUTF8( aLcsc ) + wxS( ".footprint" ), wxS( "json" ) );

    if( !writeFile( file.GetFullPath(), dataStr.dump() ) )
    {
        aError = "cannot write " + file.GetFullPath().ToStdString();
        return false;
    }

    try
    {
        PCB_IO_EASYEDA io;
        aPart.footprint = io.FootprintLoad( file.GetFullPath(), wxString::FromUTF8( aPart.package ) );
    }
    catch( const IO_ERROR& e )
    {
        aError = aLcsc + ": EasyEDA import failed: " + e.What().ToStdString();
        return false;
    }
    catch( const std::exception& e )
    {
        aError = aLcsc + ": EasyEDA import failed: " + e.what();
        return false;
    }

    if( !aPart.footprint )
    {
        aError = aLcsc + ": EasyEDA import produced no footprint";
        return false;
    }

    FOOTPRINT& fp = *aPart.footprint;
    tidy( fp );

    if( aTrimSilk )
        aPart.silkTrimmed = trimSilk( fp, aPart.silkOverPads, aPart.silkRemoved );
    modelNode( dataStr, aPart );

    UTF8 name = LIB_ID::FixIllegalChars( UTF8( aPart.package ), false );
    aPart.package = name.c_str();
    fp.SetFPID( LIB_ID( wxString::FromUTF8( LIB_NICKNAME ), wxString::FromUTF8( aPart.package ) ) );

    wxString desc = wxString::FromUTF8( aPart.package );

    if( !aPart.title.empty() )
        desc << wxS( ", used by " ) << wxString::FromUTF8( aPart.title ) << wxS( " (LCSC " )
             << wxString::FromUTF8( aLcsc ) << wxS( ")" );

    if( !aPart.datasheet.empty() )
        desc << wxS( ", " ) << wxString::FromUTF8( aPart.datasheet );

    desc << wxS( ". " ) << wxString::FromUTF8( ATTRIBUTION );
    fp.SetLibDescription( desc );
    fp.SetKeywords( wxString::FromUTF8( aLcsc + " " + aPart.title + " LCSC EasyEDA" ) );
    fp.SetReference( wxS( "REF**" ) );
    fp.SetValue( wxString::FromUTF8( !aPart.value.empty() ? aPart.value
                                     : aPart.title.empty() ? aPart.package : aPart.title ) );

    if( !aPart.datasheet.empty() )
        fp.GetField( FIELD_T::DATASHEET )->SetText( wxString::FromUTF8( aPart.datasheet ) );

    setField( fp, wxS( "LCSC" ), wxString::FromUTF8( aLcsc ) );
    return true;
}


/// The folder of the board's project (or of the board file); empty when there is none.
wxString projectDir( BOARD* aBoard )
{
    wxString dir;

    if( PROJECT* prj = aBoard->GetProject(); prj && !prj->GetProjectPath().IsEmpty() )
        dir = prj->GetProjectPath();
    else if( !aBoard->GetFileName().IsEmpty() )
        dir = wxFileName( aBoard->GetFileName() ).GetPath();

    return wxFileName::DirExists( dir ) ? dir : wxString();
}


/// Make an open editor see what was just written: reload the LCSC library (both kinds of
/// libraries are cached by the library manager).
void refreshLibrary( bool aSymbols, std::string& aNote )
{
    LIBRARY_TABLE_TYPE type = aSymbols ? LIBRARY_TABLE_TYPE::SYMBOL : LIBRARY_TABLE_TYPE::FOOTPRINT;

    try
    {
        LIBRARY_MANAGER& mgr = Pgm().GetLibraryManager();
        mgr.ReloadLibraryEntry( type, wxString::FromUTF8( LIB_NICKNAME ), LIBRARY_TABLE_SCOPE::PROJECT );
        mgr.LoadLibraryEntry( type, wxString::FromUTF8( LIB_NICKNAME ) );
    }
    catch( ... )
    {
        aNote = "saved; reopen the project if the library browser doesn't show it yet";
    }
}


/**
 * Add the LCSC row to the project fp-lib-table (or sym-lib-table) once, then reload that table
 * and the library itself.
 * @return true when the row was added now.
 */
bool registerLibrary( const wxString& aDir, bool aSymbols, std::string& aNote )
{
    const char* uri = aSymbols ? "${KIPRJMOD}/lcsc.kicad_sym" : "${KIPRJMOD}/lcsc.pretty";

    switch( kicadd::AddProjectLibrary( aDir, aSymbols, LIB_NICKNAME, uri,
                                       std::string( "LCSC parts fetched by KiCadD; " ) + ATTRIBUTION, aNote ) )
    {
    case kicadd::LIBTABLE_RESULT::ADDED:
        refreshLibrary( aSymbols, aNote );
        return true;

    case kicadd::LIBTABLE_RESULT::PRESENT:
    case kicadd::LIBTABLE_RESULT::CONFLICT:     // the user's own LCSC row: theirs to keep
        refreshLibrary( aSymbols, aNote );
        return false;

    default:
        return false;
    }
}

} // namespace


std::string Normalize( const std::string& aLcsc )
{
    std::string s;

    for( char c : aLcsc )
    {
        if( !std::isspace( static_cast<unsigned char>( c ) ) )
            s += static_cast<char>( std::toupper( static_cast<unsigned char>( c ) ) );
    }

    if( !s.empty() && s[0] != 'C' )
        s = "C" + s;

    static const std::regex re( "^C[0-9]{1,12}$" );
    return std::regex_match( s, re ) ? s : std::string();
}


int RequestsLately()
{
    std::lock_guard<std::mutex> lock( g_partsLock );
    const auto                  since = std::chrono::steady_clock::now() - std::chrono::minutes( 3 );

    while( !g_partRequests.empty() && g_partRequests.front() < since )
        g_partRequests.pop_front();

    return (int) g_partRequests.size();
}


bool CachedToday( const std::string& aLcsc )
{
    wxFileName cached( cacheDir(), wxString::FromUTF8( Normalize( aLcsc ) ), wxS( "json" ) );
    return cached.FileExists() && cached.GetModificationTime().IsSameDate( wxDateTime::Now() );
}


/// A chip resistor, ceramic capacitor or LED drawn from the parts index's fields (package, value,
/// maker, part number): the pads are lib_create_footprint's, the symbol goes to the converter in
/// EasyEDA's own format so that it is made and filed like any other. false: not such a part.
static bool localPart( PART& aPart )
{
    INDEX_ENTRY e;

    if( !IndexEntry( aPart.lcsc, e ) || e.mfr.empty() )
        return false;

    const bool led = e.cls.find( "LED Indication" ) == 0;
    const char* kind = e.cls.find( "Chip Resistor" ) == 0 ? "R"
                       : e.cls.find( "Multilayer Ceramic" ) == 0 ? "C" : led ? "LED" : nullptr;

    if( !kind )
        return false;

    // two or three colours in one part: more than two pads
    if( led )
    {
        auto has = [&]( const char* aWord ) { return e.description.find( aWord ) != std::string::npos; };

        if( has( "RGB" ) || has( "ual" ) || has( "Bi-" ) || has( "bi-" )
            || (int) has( "Red" ) + (int) has( "Green" ) + (int) has( "Blue" ) > 1 )
            return false;
    }

    kicadd::board::FpCreate chip;
    std::string             name, text, err;
    int                     pads = 0;
    chip.set_kind( "chip" );
    chip.set_size( e.package );
    chip.set_prefix( kind );

    if( !kicadd::MakeFootprint( chip, name, text, pads, err ) )   // (another size than its list)
        return false;

    try
    {
        PCB_IO_KICAD_SEXPR io;
        std::unique_ptr<BOARD_ITEM> item( io.Parse( wxString::FromUTF8( text ) ) );

        if( !item || item->Type() != PCB_FOOTPRINT_T )
            return false;

        aPart.footprint.reset( static_cast<FOOTPRINT*>( item.release() ) );
    }
    catch( const IO_ERROR& )
    {
        return false;
    }

    // "10k", "100nF": as the description writes it, else from the index's number
    if( !led )
    {
        static const std::regex shown( "(^| )([0-9.]+(p|n|u|m|k|M|\xc2\xb5)?(F|\xce\xa9))( |$)" );
        std::smatch             m;

        if( std::regex_search( e.description, m, shown ) )
        {
            aPart.value = m[2];
        }
        else if( e.value >= 0 )
        {
            static const std::pair<double, const char*> scales[] = { { 1e6, "M" }, { 1e3, "k" }, { 1, "" }, { 1e-3, "m" },
                                                                     { 1e-6, "u" }, { 1e-9, "n" }, { 1e-12, "p" } };

            for( const auto& [scale, letter] : scales )
            {
                if( e.value >= scale * 0.9999 || ( scale == 1e-12 ) || ( e.value == 0 && scale == 1 ) )
                {
                    char buf[48];
                    std::snprintf( buf, sizeof( buf ), "%.4g%s%s", e.value / scale, letter, *kind == 'C' ? "F" : "" );
                    aPart.value = buf;
                    break;
                }
            }
        }

        if( size_t ohm = aPart.value.find( "\xce\xa9" ); ohm != std::string::npos )
            aPart.value.erase( ohm );
    }

    aPart.local = true;
    aPart.title = e.mfr;
    aPart.package = name;
    aPart.description = e.description;
    aPart.stock = e.stock;
    aPart.jlcSmt = e.stock > 0;
    aPart.jlcClass = e.kind == "extended" ? "Extended Part" : e.kind == "preferred" ? "Preferred Part" : "Basic Part";
    aPart.asOf = e.date;
    aPart.modelNote = "no 3D model (drawn here)";

    FOOTPRINT& fp = *aPart.footprint;
    fp.SetFPID( LIB_ID( wxString::FromUTF8( LIB_NICKNAME ), wxString::FromUTF8( name ) ) );
    fp.SetReference( wxS( "REF**" ) );
    fp.SetValue( wxString::FromUTF8( aPart.value.empty() ? aPart.title : aPart.value ) );
    fp.SetLibDescription( wxString::FromUTF8( name + ". " + LOCAL_ATTRIBUTION ) );
    fp.SetKeywords( wxString::FromUTF8( aPart.lcsc + " " + aPart.title + " LCSC" ) );
    setField( fp, wxS( "LCSC" ), wxString::FromUTF8( aPart.lcsc ) );

    // the symbol, in EasyEDA's units (10 mil): pin ends 40 apart, a grid step either way
    auto pin = []( const char* aNumber, const char* aName, int aX, int aDir )
    {
        const std::string n = aNumber, x = std::to_string( aX ), y = "0";
        const std::string side = aDir > 0 ? "0" : "180", inner = std::to_string( aX - aDir * 10 );
        return "P~show~0~" + n + "~" + x + "~" + y + "~" + side + "~k" + n + "~0^^" + x + "~" + y + "^^M " + inner + " 0 h "
               + std::to_string( aDir * 10 ) + "~#880000^^0~" + inner + "~0~0~" + aName + "~" + ( aDir > 0 ? "end" : "start" )
               + "~~~#880000^^0~" + inner + "~-4~0~" + n + "~" + ( aDir > 0 ? "start" : "end" ) + "~~~#880000^^0~" + x + "~0^^0~M "
               + x + " 0";
    };
    auto line = []( const char* aPoints ) { return std::string( "PL~" ) + aPoints + "~#880000~1~0~none~k9~0"; };

    json shape = json::array( { pin( "1", led ? "K" : "1", -20, -1 ), pin( "2", led ? "A" : "2", 20, 1 ) } );

    if( led )
    {
        for( const char* points : { "-10 0 -5 0", "10 0 5 0", "-5 -5 -5 5", "5 -5 5 5 -5 0 5 -5", "-3 -7 -8 -12 -8 -9",
                                    "-8 -12 -5 -12", "2 -7 -3 -12 -3 -9", "-3 -12 0 -12" } )
            shape.push_back( line( points ) );
    }
    else if( *kind == 'C' )
    {
        for( const char* points : { "-10 0 -2 0", "10 0 2 0", "-2 -8 -2 8", "2 -8 2 8" } )
            shape.push_back( line( points ) );
    }
    else
    {
        shape.push_back( line( "-10 -4 10 -4 10 4 -10 4 -10 -4" ) );
    }

    json para = { { "pre", std::string( kind ) + "?" }, { "name", aPart.title }, { "package", name },
                  { "Supplier", "LCSC" }, { "Manufacturer", e.manufacturer }, { "Manufacturer Part", e.mfr },
                  { "Supplier Part", aPart.lcsc } };

    if( !aPart.value.empty() )
        para["Value"] = aPart.value;

    const json doc = { { "success", true },
                       { "result",
                         { { "title", aPart.title },
                           { "dataStr",
                             { { "head", { { "docType", "2" }, { "c_para", para }, { "x", 0 }, { "y", 0 } } },
                               { "canvas", "CA~1000~1000~#FFFFFF~yes~#CCCCCC~5~1000~1000~line~5~pixel~5~0~0" },
                               { "shape", shape },
                               { "BBox", { { "x", -20 }, { "y", -12 }, { "width", 40 }, { "height", 20 } } } } } } } };

    // not under the name of EasyEDA's own answer: that one is asked for again
    return writeFile( wxFileName( cacheDir(), wxString::FromUTF8( aPart.lcsc ) + wxS( ".local" ), wxS( "json" ) ).GetFullPath(),
                      doc.dump() );
}


bool FetchPart( const std::string& aLcsc, bool aRefresh, PART& aPart, std::string& aError, bool aModel,
                bool aTrimSilk )
{
    aPart = PART();
    aPart.lcsc = Normalize( aLcsc );

    if( aPart.lcsc.empty() )
    {
        aError = "not an LCSC part number: \"" + aLcsc + "\" (expected e.g. C8734)";
        return false;
    }

    wxFileName cached( cacheDir(), wxString::FromUTF8( aPart.lcsc ), wxS( "json" ) );
    bool       offline = wxGetEnv( wxS( "KICADD_LCSC_OFFLINE" ), nullptr );
    std::string body;

    if( cached.FileExists() && ( !aRefresh || offline ) && readFile( cached.GetFullPath(), body ) )
    {
        aPart.fromCache = true;
    }
    else if( offline )
    {
        aError = aPart.lcsc + " is not in the cache (" + cached.GetPath().ToStdString()
                 + ") and KICADD_LCSC_OFFLINE is set";
        return false;
    }
    else
    {
        std::string url = API_URL, netError;

        if( wxString other; wxGetEnv( wxS( "KICADD_LCSC_API" ), &other ) && !other.IsEmpty() )   // (tests)
            url = other.ToStdString( wxConvUTF8 );

        if( size_t at = url.find( "%s" ); at != std::string::npos )
            url.replace( at, 2, aPart.lcsc );

        if( httpGet( url, body, netError, true ) )
        {
            // only keep answers that are a part; "not found" is not worth caching
            json probe = json::parse( body, nullptr, false );

            if( !probe.is_discarded() && probe.value( "success", false ) && probe.contains( "result" )
                && probe["result"].is_object() )
            {
                writeFile( cached.GetFullPath(), body );
            }
        }
        else if( cached.FileExists() && readFile( cached.GetFullPath(), body ) )
        {
            aPart.fromCache = true;
            aPart.note = "network failed (" + netError + "), used the cached copy from "
                         + cached.GetModificationTime().FormatISODate().ToStdString();
        }
        else
        {
            if( int left = refusedFor(); left && localPart( aPart ) )
            {
                aPart.note = "easyeda.com refuses part requests now (asked again from "
                             + ( wxDateTime::Now() + wxTimeSpan::Seconds( left ) ).Format( wxS( "%H:%M:%S" ) ).ToStdString()
                             + "): symbol and footprint " + aPart.package + " drawn here from the parts index of " + aPart.asOf
                             + ", fields filled in, no 3D model; good to use";
                return true;
            }

            const bool refused = refusedFor() > 0;
            aPart = PART();
            aPart.lcsc = Normalize( aLcsc );
            aError = "fetching " + aPart.lcsc + " from easyeda.com failed: " + netError
                     + ( refused ? ". Meanwhile go on with parts already fetched, and with chip resistors, capacitors and "
                                   "LEDs (drawn here from the parts index when it has them)" : "" );
            return false;
        }
    }

    aPart.asOf = ( aPart.fromCache && cached.FileExists() ? cached.GetModificationTime() : wxDateTime::Now() )
                         .FormatISODate()
                         .ToStdString();

    json doc = json::parse( body, nullptr, false );

    if( doc.is_discarded() )
    {
        aError = aPart.lcsc + ": the EasyEDA answer is not JSON";
        return false;
    }

    if( !doc.value( "success", false ) || !doc.contains( "result" ) || !doc["result"].is_object() )
    {
        std::string msg = str( doc, "message" );
        // S3-9: LCSC can sell a part EasyEDA has no symbol / footprint for: say it is the CAD data missing
        aError = aPart.lcsc + ": EasyEDA has no symbol / footprint for it" + ( msg.empty() ? "" : " (\"" + msg + "\")" )
                 + ". That is not stock: LCSC may still sell it (lcsc_search says). Draw it with lib_create_symbol "
                   "and lib_create_footprint from the datasheet, or pick a part that has the data";
        return false;
    }

    try
    {
        if( !convert( doc["result"], aPart.lcsc, aPart, aError, aTrimSilk ) )
            return false;

        if( aModel )
            attachModel( aPart, aRefresh );

        return true;
    }
    catch( const json::exception& e )
    {
        aError = aPart.lcsc + ": unexpected EasyEDA data: " + e.what();
        return false;
    }
}


bool SaveToProjectLibrary( BOARD* aBoard, PART& aPart, SAVED& aSaved, std::string& aError, bool aReplace )
{
    if( !aBoard )
    {
        aError = "nothing to save";
        return false;
    }

    wxString dir = projectDir( aBoard );

    if( dir.IsEmpty() )
    {
        aError = "the board is not saved in a folder yet, so there is no project library";
        return false;
    }

    return SaveToProjectLibrary( dir, aPart, aSaved, aError, aReplace );
}


/// The footprint as a library writes it, without uuids, nets, path and position: two footprints
/// with the same text are the same footprint (a hand-edited file is parsed first, so its layout
/// does not matter).
static std::string libraryText( const FOOTPRINT* aFp )
{
    PCB_IO_KICAD_SEXPR io( CTL_FOR_LIBRARY );
    io.Format( aFp );

    // the fields' and items' uuids are written all the same (new ones on every import)
    static const std::regex uuid( R"(\(uuid "[^"]*"\))" );
    return std::regex_replace( io.GetStringOutput( true ), uuid, "" );
}


bool SaveToProjectLibrary( const wxString& dir, PART& aPart, SAVED& aSaved, std::string& aError, bool aReplace )
{
    aSaved = SAVED();

    if( !aPart.footprint )
    {
        aError = "nothing to save";
        return false;
    }

    wxFileName lib( dir, wxEmptyString );
    lib.AppendDir( wxS( "lcsc.pretty" ) );

    if( !lib.DirExists() && !wxFileName::Mkdir( lib.GetPath(), wxS_DIR_DEFAULT, wxPATH_MKDIR_FULL ) )
    {
        aError = "cannot create " + lib.GetPath().ToStdString();
        return false;
    }

    try
    {
        // The library footprint is shared by every part with that package (R0603 for all the
        // 0603 resistors): the part number belongs to the part, not to it, or a 1k resistor
        // using it would go into the BOM as the 10k it was fetched for.
        std::unique_ptr<FOOTPRINT> shared( static_cast<FOOTPRINT*>( aPart.footprint->Clone() ) );

        if( PCB_FIELD* f = shared->GetField( wxS( "LCSC" ) ) )
        {
            shared->Remove( f );
            delete f;
        }

        // nor the part's value, title or datasheet: fetching another part on the same package
        // would rewrite the file (noise in git) for nothing about the footprint
        const wxString package = wxString::FromUTF8( aPart.package );
        shared->SetValue( package );
        shared->SetLibDescription( package + wxS( ". " )
                                   + wxString::FromUTF8( aPart.local ? LOCAL_ATTRIBUTION : ATTRIBUTION ) );
        shared->SetKeywords( package + ( aPart.local ? wxString( wxS( " LCSC" ) ) : wxString( wxS( " LCSC EasyEDA" ) ) ) );

        if( PCB_FIELD* f = shared->GetField( FIELD_T::DATASHEET ) )
            f->SetText( wxEmptyString );

        const wxFileName file( lib.GetPath(), package, wxS( "kicad_mod" ) );
        std::unique_ptr<FOOTPRINT> existing;

        if( file.FileExists() && !aReplace )
        {
            try
            {
                PCB_IO_KICAD_SEXPR reader;
                existing = reader.FootprintLoad( lib.GetPath(), package );
            }
            catch( const IO_ERROR& )
            {
                existing.reset();   // unreadable: written again below, as before
            }
        }

        // pads with no number that the library's file numbers at the same spot (a shell numbered
        // by unnumbered_pads before): not an edit of the user's
        bool numberedBefore = false;

        if( existing )
        {
            std::unique_ptr<FOOTPRINT> numbered( static_cast<FOOTPRINT*>( shared->Clone() ) );

            for( PAD* pad : numbered->Pads() )
            {
                if( !pad->GetNumber().IsEmpty() )
                    continue;

                for( const PAD* was : existing->Pads() )
                {
                    if( !was->GetNumber().IsEmpty() && was->GetPosition() == pad->GetPosition() )
                    {
                        pad->SetNumber( was->GetNumber() );

                        if( pad->GetAttribute() == PAD_ATTRIB::NPTH && was->GetAttribute() == PAD_ATTRIB::PTH )
                            pad->SetAttribute( PAD_ATTRIB::PTH );   // as NumberUnnumberedPads does

                        numberedBefore = true;
                        break;
                    }
                }
            }

            if( numberedBefore && libraryText( existing.get() ) != libraryText( numbered.get() ) )
                numberedBefore = false;
        }

        if( existing && ( numberedBefore || libraryText( existing.get() ) != libraryText( shared.get() ) ) )
        {
            // the project's own version (a shell pad plated by hand, ...): placed as it is, with
            // this part's fields (value, LCSC number) on it
            std::unique_ptr<FOOTPRINT> mine( static_cast<FOOTPRINT*>( existing->Clone() ) );
            mine->SetFPID( aPart.footprint->GetFPID() );
            mine->SetValue( aPart.footprint->GetValue() );

            if( const PCB_FIELD* ds = aPart.footprint->GetField( FIELD_T::DATASHEET ) )
                if( PCB_FIELD* to = mine->GetField( FIELD_T::DATASHEET ) )
                    to->SetText( ds->GetText() );

            for( const PCB_FIELD* f : aPart.footprint->GetFields() )
            {
                if( f->IsMandatory() )
                    continue;

                if( PCB_FIELD* to = mine->GetField( f->GetName() ) )
                    to->SetText( f->GetText() );
                else
                {
                    PCB_FIELD* add = static_cast<PCB_FIELD*>( f->Clone() );
                    add->SetParent( mine.get() );
                    mine->Add( add );
                }
            }

            aPart.footprint = std::move( mine );

            if( !numberedBefore )
            {
                aSaved.kept = true;
                aSaved.note = "kept lcsc.pretty/" + aPart.package + ".kicad_mod: it differs from what the "
                              "EasyEDA data gives (edited in the project?); placed as the library has it, "
                              "lcsc_fetch refresh=true replaces it";
            }
        }
        else if( !existing || aReplace )
        {
            PCB_IO_KICAD_SEXPR io;
            io.FootprintSave( lib.GetPath(), shared.get() );
        }
    }
    catch( const IO_ERROR& e )
    {
        aError = "saving to " + lib.GetPath().ToStdString() + " failed: " + e.What().ToStdString();
        return false;
    }

    // its 3D model next to the library
    std::string modelError;

    if( !aPart.wrl.empty() )
    {
        wxFileName shapes( dir, wxString::FromUTF8( aPart.package ), wxS( "wrl" ) );
        shapes.AppendDir( wxString::FromUTF8( MODEL_DIR ) );

        if( !shapes.DirExists() )
            wxFileName::Mkdir( shapes.GetPath(), wxS_DIR_DEFAULT, wxPATH_MKDIR_FULL );

        std::string have;

        if( !aReplace && shapes.FileExists() && readFile( shapes.GetFullPath(), have ) && have != aPart.wrl )
            modelError = "kept lcsc.3dshapes/" + aPart.package + ".wrl (it differs from EasyEDA's; refresh=true replaces it)";
        else if( have != aPart.wrl && !writeFile( shapes.GetFullPath(), aPart.wrl ) )
            modelError = "the 3D model could not be written to " + shapes.GetFullPath().ToStdString();
    }

    aSaved.libId = std::string( LIB_NICKNAME ) + ":" + aPart.package;
    aSaved.file = wxFileName( lib.GetPath(), wxString::FromUTF8( aPart.package ), wxS( "kicad_mod" ) )
                          .GetFullPath()
                          .ToStdString();

    std::string tableNote;
    aSaved.registered = registerLibrary( dir, false, tableNote );

    if( !tableNote.empty() )
        aSaved.note += ( aSaved.note.empty() ? "" : "; " ) + tableNote;

    if( !modelError.empty() )
        aSaved.note += ( aSaved.note.empty() ? "" : "; " ) + modelError;

    return true;
}


bool SaveSymbolToProjectLibrary( BOARD* aBoard, KIWAY* aKiway, const PART& aPart,
                                 SAVED_SYMBOL& aSaved, std::string& aError, bool aReplace )
{
    wxString dir = aBoard ? projectDir( aBoard ) : wxString();

    if( dir.IsEmpty() )
    {
        aError = "the board is not saved in a folder yet, so there is no project library";
        return false;
    }

    return SaveSymbolToProjectLibrary( dir, aKiway, aPart, aSaved, aError, aReplace );
}


bool SaveSymbolToProjectLibrary( const wxString& dir, KIWAY* aKiway, const PART& aPart,
                                 SAVED_SYMBOL& aSaved, std::string& aError, bool aReplace )
{
    aSaved = SAVED_SYMBOL();

    KIFACE_KICADD_LCSC_SYMBOL_SERVICE::Type service = nullptr;

    try
    {
        // loads _eeschema.kiface on first use; throws when it can't
        if( aKiway )
            service = GetKifaceService<KIFACE_KICADD_LCSC_SYMBOL_SERVICE>( aKiway->KiFACE( KIWAY::FACE_SCH ) );
    }
    catch( const IO_ERROR& e )
    {
        aError = "the schematic module (eeschema) could not be loaded: " + e.What().ToStdString( wxConvUTF8 );
        return false;
    }

    if( !service )
    {
        aError = "the schematic module (eeschema) is not available";
        return false;
    }

    wxFileName source( cacheDir(), wxString::FromUTF8( aPart.lcsc + ( aPart.local ? ".local" : "" ) ), wxS( "json" ) );
    const std::string attribution = aPart.local ? LOCAL_ATTRIBUTION : ATTRIBUTION;
    wxFileName lib( dir, wxS( "lcsc" ), wxS( "kicad_sym" ) );

    std::string desc = aPart.title + " (LCSC " + aPart.lcsc + ")";

    if( !aPart.description.empty() )
        desc += ", " + aPart.description;

    if( !aPart.datasheet.empty() )
        desc += ", " + aPart.datasheet;

    desc += ". " + attribution;

    json req = { { "source", source.GetFullPath().ToStdString( wxConvUTF8 ) },
                 { "library", lib.GetFullPath().ToStdString( wxConvUTF8 ) },
                 { "lcsc", aPart.lcsc },
                 { "footprint", std::string( LIB_NICKNAME ) + ":" + aPart.package },
                 { "datasheet", aPart.datasheet },
                 { "description", desc },
                 { "keywords", aPart.lcsc + " " + aPart.title + ( aPart.local ? " LCSC" : " LCSC EasyEDA" ) },
                 { "attribution", attribution },
                 { "replace", aReplace } };

    if( !aPart.pinTypeSet.empty() )
        req["pin_types_set"] = aPart.pinTypeSet;

    // what kind of part it is, for its pin types: EasyEDA's own tags are often missing
    if( INDEX_ENTRY idx; IndexEntry( aPart.lcsc, idx ) )
        req["class"] = idx.cls;

    json ans = json::parse( ( *service )( wxString::FromUTF8( req.dump() ) ).ToStdString( wxConvUTF8 ),
                            nullptr, false );

    if( ans.is_discarded() || !ans.value( "ok", false ) )
    {
        aError = ans.is_discarded() ? "no answer from the symbol converter" : str( ans, "error" );
        return false;
    }

    aSaved.libId = std::string( LIB_NICKNAME ) + ":" + str( ans, "name" );
    aSaved.file = lib.GetFullPath().ToStdString( wxConvUTF8 );
    aSaved.reference = str( ans, "reference" );
    aSaved.units = ans.value( "units", 1 );
    aSaved.pinTypes = str( ans, "pin_types" );

    for( const json& p : ans.value( "pins", json::array() ) )
        aSaved.pins.push_back( p.get<std::string>() );

    const json pinNames = ans.value( "pin_names", json::object() );   // a named copy: items() keeps no temporary

    for( const auto& [number, name] : pinNames.items() )
    {
        if( name.is_string() )
            aSaved.pinNames[number] = name.get<std::string>();
    }

    if( ans.value( "kept", false ) )
    {
        aSaved.kept = true;

        if( str( ans, "source" ) == LOCAL_ATTRIBUTION )
            aSaved.note = aPart.local ? "" : "the project has the " + aSaved.libId + " KiCadD drew while easyeda.com refused: "
                                              "kept, so that every one is the same; lcsc_fetch refresh=true takes EasyEDA's";
        else
            aSaved.note = "kept the symbol " + aSaved.libId + " in lcsc.kicad_sym: it differs from what the EasyEDA "
                      "data gives (edited in the project?); placed as the library has it, lcsc_fetch "
                      "refresh=true replaces it";
    }

    std::string tableNote;
    aSaved.registered = registerLibrary( dir, true, tableNote );

    if( !tableNote.empty() )
        aSaved.note += ( aSaved.note.empty() ? "" : "; " ) + tableNote;

    return true;
}

bool FetchAndSave( const wxString& aProjectDir, KIWAY* aKiway, const std::string& aLcsc, bool aRefresh,
                   FETCHED& aOut, std::string& aError )
{
    aOut = FETCHED();

    if( !FetchPart( aLcsc, aRefresh, aOut.part, aError ) )
        return false;

    auto addNote = [&]( const std::string& aText )
    {
        if( !aText.empty() )
            aOut.note += ( aOut.note.empty() ? "" : "; " ) + aText;
    };

    addNote( aOut.part.note );

    if( aProjectDir.IsEmpty() || !wxFileName::DirExists( aProjectDir ) )
    {
        addNote( "not saved: the project is not saved in a folder yet" );
        return true;
    }

    std::string err;
    aOut.footprintSaved = SaveToProjectLibrary( aProjectDir, aOut.part, aOut.footprint, err, aRefresh );
    addNote( aOut.footprintSaved ? aOut.footprint.note : "footprint not saved: " + err );

    err.clear();
    aOut.symbolSaved = SaveSymbolToProjectLibrary( aProjectDir, aKiway, aOut.part, aOut.symbol, err, aRefresh );
    addNote( aOut.symbolSaved ? aOut.symbol.note : "symbol not saved: " + err );

    if( aOut.symbolSaved )
    {
        bool renumbered = false;
        addNote( NumberUnnumberedPads( aOut.part, aOut.symbol.pins, "", renumbered ) );

        if( renumbered )   // the footprint as it is now (the library's own when that was kept)
            aOut.footprintSaved = SaveToProjectLibrary( aProjectDir, aOut.part, aOut.footprint, err, true );
    }
    return true;
}


std::string NumberUnnumberedPads( PART& aPart, const std::vector<std::string>& aSymbolPins, const std::string& aBind,
                                  bool& aChanged )
{
    aChanged = false;

    if( !aPart.footprint )
        return "";

    std::vector<PAD*>     bare;
    std::set<std::string> numbered;

    // an NPTH with copper (EasyEDA's USB-C shell legs come as pad "", np_thru_hole, *.Cu) is a
    // shell pad too: as an NPTH its copper is on no net, plated it joins the shell pin
    int unplated = 0;

    for( PAD* pad : aPart.footprint->Pads() )
    {
        if( ( pad->GetLayerSet() & LSET::AllCuMask() ).none() )
            continue;

        if( pad->GetAttribute() == PAD_ATTRIB::NPTH )
        {
            // a ring of copper round the hole; a locating peg's hole is as big as its "pad"
            const PCB_LAYER_ID cu = pad->GetLayerSet().test( F_Cu ) ? F_Cu : B_Cu;
            const VECTOR2I     size = pad->GetSize( cu ), drill = pad->GetDrillSize();
            const int          ring = std::min( size.x - drill.x, size.y - drill.y );

            if( !pad->GetNumber().IsEmpty() || ring < pcbIUScale.mmToIU( 0.02 ) )
                continue;

            ++unplated;
        }

        if( pad->GetNumber().IsEmpty() )
            bare.push_back( pad );
        else
            numbered.insert( pad->GetNumber().ToStdString( wxConvUTF8 ) );
    }

    if( bare.empty() )
        return aBind.empty() ? "" : "unnumbered_pads " + aBind + ": every copper pad has a number already";

    std::vector<std::string> padless;

    for( const std::string& p : aSymbolPins )
        if( !numbered.count( p ) )
            padless.push_back( p );

    std::string list;

    for( const std::string& p : padless )
        list += ( list.empty() ? "" : ", " ) + p;

    std::string bind = aBind;
    const bool  asked = !bind.empty();

    if( asked && std::find( aSymbolPins.begin(), aSymbolPins.end(), bind ) == aSymbolPins.end() )
        return std::to_string( bare.size() ) + " copper pad(s) with no number: unnumbered_pads " + bind
               + " is no pin of the symbol" + ( list.empty() ? "" : " (its pins with no pad: " + list + ")" );

    if( !asked && padless.size() == 1 )
        bind = padless[0];

    const std::string n = std::to_string( bare.size() );

    if( bind.empty() )
    {
        char at[48];
        std::snprintf( at, sizeof( at ), " (one at %.2f, %.2f mm)", bare[0]->GetPosition().x / 1e6, bare[0]->GetPosition().y / 1e6 );
        return n + " copper pad(s) with no number" + at + ", a shell or tab: on no net as they are"
               + ( unplated ? " (" + std::to_string( unplated ) + " of them non-plated holes with copper: numbering plates them)" : "" )
               + "; "
               + ( padless.empty() ? std::string( "the symbol has no pin for them" )
                                   : "unnumbered_pads=<pin> numbers them (the symbol's pins with no pad: " + list + ")" );
    }

    for( PAD* pad : bare )
    {
        pad->SetNumber( wxString::FromUTF8( bind ) );

        if( pad->GetAttribute() == PAD_ATTRIB::NPTH )   // copper on a hole that is not plated: plated now
            pad->SetAttribute( PAD_ATTRIB::PTH );
    }

    aChanged = true;
    return n + " copper pad(s) with no number (a shell or tab) numbered " + bind
           + ( asked ? " as asked" : ", the symbol's one pin with no pad" )
           + ( unplated ? " (" + std::to_string( unplated ) + " non-plated holes with copper made plated)" : "" )
           + ": they join its net";
}


std::string SilkNote( const PART& aPart )
{
    std::string t;

    if( const int cut = aPart.silkTrimmed - aPart.silkRemoved; aPart.silkTrimmed )
        t = "silkscreen: "
            + ( cut ? std::to_string( cut ) + " line(s) over the pads cut back to 0.05 mm from the mask opening" : std::string() )
            + ( cut && aPart.silkRemoved ? ", " : "" )
            + ( aPart.silkRemoved ? std::to_string( aPart.silkRemoved ) + " line(s) removed whole (nothing of them clear of the pads)"
                                  : std::string() )
            + " (trim_silk: false keeps EasyEDA's)";

    if( aPart.silkOverPads )
        t += std::string( t.empty() ? "silkscreen: " : "; " ) + std::to_string( aPart.silkOverPads )
             + " arc / circle / shape(s) still over a pad (not cut: fix in lcsc.pretty)";

    return t;
}


std::string Summary( const PART& aPart )
{
    std::string s = aPart.lcsc + " " + aPart.title + ":";

    if( aPart.stock >= 0 )
        s += " LCSC stock " + std::to_string( aPart.stock ) + ",";

    if( aPart.priceUsd >= 0 )
    {
        char price[48];
        std::snprintf( price, sizeof( price ), " US$%.4g,", aPart.priceUsd );
        s += price;
    }

    s += aPart.jlcSmt ? " JLC assembly" + ( aPart.jlcClass.empty() ? "" : " (" + aPart.jlcClass + ")" )
                      : std::string( " no JLC assembly" );
    s += " -- EasyEDA, as of " + aPart.asOf;
    return s + IndexComparison( aPart );
}


std::string IndexComparison( const PART& aPart )
{
    // lcsc_search reads the parts index (jlcparts): say what it holds for this part too, and
    // when the two disagree, so neither reads as the tool contradicting itself
    INDEX_ENTRY idx;

    if( aPart.local || !IndexEntry( aPart.lcsc, idx ) )
        return "";

    const bool  differs = ( idx.stock > 0 ) != aPart.jlcSmt;
    std::string s = std::string( differs ? "; differs from" : "; agrees with" ) + " the parts index (jlcparts "
                    + idx.date + ", what lcsc_search reads): JLC stock " + std::to_string( idx.stock ) + ", " + idx.kind;

    if( differs )
        s += aPart.asOf >= idx.date ? " (EasyEDA's answer is the newer; jlcpcb.com/parts has the truth)"
                                    : " (the index is the newer: refresh=true asks EasyEDA again)";

    return s;
}

} // namespace kicadd::lcsc


wxString KicaddLcscFetchService( const wxString& aRequest, KIWAY* aKiway )
{
    using namespace kicadd::lcsc;

    json req = json::parse( aRequest.ToStdString( wxConvUTF8 ), nullptr, false );
    json out;

    if( req.is_discarded() || !req.is_object() )
        return wxS( "{\"ok\":false,\"error\":\"bad request\"}" );

    // the classes of parts, from the index on disk (never downloads: none, no answers)
    if( req.contains( "classes" ) && req["classes"].is_array() )
    {
        out = { { "ok", true }, { "classes", json::object() } };

        for( const json& lcsc : req["classes"] )
        {
            INDEX_ENTRY e;

            if( lcsc.is_string() && IndexEntry( lcsc.get<std::string>(), e ) && !e.cls.empty() )
                out["classes"][lcsc.get<std::string>()] = e.cls;
        }

        return wxString::FromUTF8( out.dump() );
    }

    FETCHED     got;
    std::string err;

    if( !FetchAndSave( wxString::FromUTF8( str( req, "project_dir" ) ), aKiway, str( req, "lcsc" ),
                       req.value( "refresh", false ), got, err ) )
    {
        out = { { "ok", false }, { "error", err } };
    }
    else
    {
        out = { { "ok", true },
                { "lcsc", got.part.lcsc },
                { "title", got.part.title },
                { "summary", Summary( got.part ) },
                { "footprint", got.footprintSaved ? got.footprint.libId : std::string() },
                { "symbol", got.symbolSaved ? got.symbol.libId : std::string() },
                { "note", got.note } };
    }

    return wxString::FromUTF8( out.dump() );
}
