/*
 * KiCadD: fabrication output. See kicadd_fab.h.
 *
 * Gerbers and drill files come from KiCad's own plotters (as `kicad-cli pcb export gerbers /
 * drill`), but run on the board in memory: the CLI jobs reload the file. BOM and CPL are
 * written here in the columns JLCPCB's upload asks for.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include "pcb/kicadd_fab.h"
#include "lcsc/kicadd_parts.h"

#include <board.h>
#include <board_design_settings.h>
#include <footprint.h>
#include <pad.h>
#include <pcb_field.h>
#include <pcb_plot_params.h>
#include <pcb_plotter.h>
#include <pcbplot.h>
#include <plotters/plotter_gerber.h>
#include <gerber_jobfile_writer.h>
#include <gendrill_excellon_writer.h>
#include <wildcards_and_files_ext.h>

#include <wx/dir.h>
#include <wx/filename.h>
#include <wx/wfstream.h>
#include <wx/zipstrm.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <tuple>

namespace kicadd
{

namespace
{

std::string str( const wxString& s ) { return s.ToStdString( wxConvUTF8 ); }

std::string csv( const std::string& aField )
{
    std::string s = "\"";

    for( char c : aField )
    {
        if( c == '"' )
            s += '"';

        s += c;
    }

    return s + "\"";
}

std::string mm( double aIU )
{
    char buf[32];
    std::snprintf( buf, sizeof( buf ), "%.4fmm", aIU / 1e6 );
    return buf;
}

/// "C25804" from the footprint's fields (sync_pcb copies the symbol's LCSC field)
std::string lcscOf( const FOOTPRINT* aFp )
{
    for( const char* name : { "LCSC", "LCSC Part #", "LCSC Part", "JLCPCB Part #", "JLC" } )
    {
        if( const PCB_FIELD* f = aFp->GetField( wxString::FromUTF8( name ) ) )
        {
            std::string v = str( f->GetText() );

            if( !v.empty() )
                return v;
        }
    }

    return {};
}

/// References in natural order: R2 before R10
bool refLess( const std::string& a, const std::string& b )
{
    auto split = []( const std::string& r )
    {
        size_t i = r.find_first_of( "0123456789" );
        std::string prefix = r.substr( 0, i );
        long        n = i == std::string::npos ? 0 : std::strtol( r.c_str() + i, nullptr, 10 );
        return std::make_tuple( prefix, n, r );
    };

    return split( a ) < split( b );
}

bool writeText( const wxString& aPath, const std::string& aText )
{
    wxFFileOutputStream out( aPath );
    return out.IsOk() && out.WriteAll( aText.data(), aText.size() ) && out.Close();
}

} // namespace


std::vector<std::string> FabProblems( BOARD* aBoard )
{
    std::vector<std::string>   problems;
    std::map<std::string, int> refCount;
    std::vector<std::string>   outside, dup;

    SHAPE_POLY_SET outline;
    const bool     haveOutline = aBoard->GetBoardPolygonOutlines( outline, false ) && outline.OutlineCount() > 0;

    for( FOOTPRINT* fp : aBoard->Footprints() )
    {
        std::string ref = str( fp->GetReference() );

        if( ref.empty() || ref[0] == '#' || ( fp->IsBoardOnly() && fp->Pads().empty() ) )   // a logo: not a part
            continue;

        refCount[ref]++;   // any two footprints of one reference: one of them is not what it says

        if( fp->IsBoardOnly() || fp->IsDNP() || fp->IsExcludedFromBOM() )
            continue;

        // not on the board: neither its origin nor the middle of its body is inside the outline
        if( haveOutline && !outline.Contains( fp->GetPosition() )
            && !outline.Contains( fp->GetBoundingBox( false ).GetCenter() ) )
            outside.push_back( ref );
    }

    for( const auto& [ref, n] : refCount )
    {
        if( n > 1 )
            dup.push_back( ref + " x" + std::to_string( n ) );
    }

    auto list = []( std::vector<std::string> aRefs )
    {
        std::sort( aRefs.begin(), aRefs.end(), refLess );
        std::string text;

        for( size_t k = 0; k < aRefs.size() && k < 10; ++k )
            text += ( k ? ", " : "" ) + aRefs[k];

        return text + ( aRefs.size() > 10 ? ", ..." : "" );
    };

    if( !dup.empty() )
        problems.push_back( "the same reference on more than one footprint (the BOM and the CPL can't tell them "
                            "apart): " + list( dup ) + "; renumber or delete the extra ones" );

    if( !outside.empty() )
        problems.push_back( std::to_string( outside.size() ) + " part(s) outside the board outline, in the BOM and "
                            "the CPL all the same: " + list( outside ) + "; place them (auto_place) or delete them" );

    return problems;
}


bool ExportFab( BOARD* aBoard, const wxString& aDir, bool aZip, kicadd::board::ExportFabResponse& aOut,
                std::string& aError )
{
    if( !wxFileName::DirExists( aDir ) && !wxFileName::Mkdir( aDir, wxS_DIR_DEFAULT, wxPATH_MKDIR_FULL ) )
    {
        aError = "cannot create " + str( aDir );
        return false;
    }

    aOut.set_dir( str( aDir ) );

    wxFileName base( aBoard->GetFileName() );

    if( base.GetName().IsEmpty() )
        base.SetName( wxS( "board" ) );

    std::vector<wxString> uploads;     // full paths, zipped

    // --- Gerbers: the copper layers, mask, silk, paste, outline
    PCB_PLOT_PARAMS opts;
    opts.SetFormat( PLOT_FORMAT::GERBER );
    opts.SetUseGerberProtelExtensions( true );
    opts.SetUseGerberX2format( true );
    opts.SetIncludeGerberNetlistInfo( true );
    opts.SetCreateGerberJobFile( true );
    opts.SetSubtractMaskFromSilk( true );
    opts.SetUseAuxOrigin( false );
    opts.SetDrillMarksType( DRILL_MARKS::NO_DRILL_SHAPE );

    LSET wanted = LSET::AllCuMask()
                  | LSET( { F_Mask, B_Mask, F_SilkS, B_SilkS, F_Paste, B_Paste, Edge_Cuts } );
    LSET layers = aBoard->GetEnabledLayers() & wanted;

    GERBER_JOBFILE_WRITER jobfile( aBoard );

    for( PCB_LAYER_ID layer : layers.SeqStackupForPlotting() )
    {
        wxFileName fn = base;
        wxString   layerName = aBoard->GetLayerName( layer );
        PCB_PLOTTER::BuildPlotFileName( &fn, aDir, layerName, GetGerberProtelExtension( layer ) );
        wxString name = fn.GetFullName();
        jobfile.AddGbrFile( layer, name );

        PLOTTER* plotter = StartPlotBoard( aBoard, &opts, layer, layerName, fn.GetFullPath(), wxEmptyString,
                                           wxEmptyString );

        if( !plotter )
        {
            aError = "cannot write " + str( fn.GetFullPath() );
            return false;
        }

        PlotBoardLayers( aBoard, plotter, LSEQ( { layer } ), opts );
        plotter->EndPlot();
        delete plotter;

        uploads.push_back( fn.GetFullPath() );
        aOut.add_files( str( name ) );
        aOut.set_layers( aOut.layers() + 1 );
    }

    {
        wxFileName fn = base;
        PCB_PLOTTER::BuildPlotFileName( &fn, aDir, wxS( "job" ), FILEEXT::GerberJobFileExtension );

        if( jobfile.CreateJobFile( fn.GetFullPath() ) )
        {
            uploads.push_back( fn.GetFullPath() );
            aOut.add_files( str( fn.GetFullName() ) );
        }
    }

    // --- Drill: Excellon, mm, decimal, PTH and NPTH apart, absolute (as the Gerbers)
    {
        EXCELLON_WRITER drill( aBoard );
        drill.SetFormat( true, EXCELLON_WRITER::DECIMAL_FORMAT, 3, 3 );
        drill.SetOptions( false, false, VECTOR2I( 0, 0 ), false );
        drill.SetRouteModeForOvalHoles( false );

        if( !drill.CreateDrillandMapFilesSet( aDir, true, false, nullptr ) )
        {
            aError = "cannot write the drill files in " + str( aDir );
            return false;
        }

        for( const wxString& f : drill.GetCreatedFiles() )
        {
            uploads.push_back( f );
            aOut.add_files( str( wxFileName( f ).GetFullName() ) );
        }
    }

    // --- BOM and CPL
    struct LINE
    {
        std::vector<std::string> refs;
        std::string              value, footprint, lcsc;
        bool                     tht = true;   // every part on it through-hole (hand-soldered, often)
    };

    // through-hole: the footprint says so, or it has plated holes (EasyEDA's imports are marked
    // neither SMD nor through-hole)
    auto throughHole = []( const FOOTPRINT* aFp )
    {
        bool plated = ( aFp->GetAttributes() & FP_THROUGH_HOLE ) != 0;

        for( const PAD* pad : aFp->Pads() )
            plated = plated || pad->GetAttribute() == PAD_ATTRIB::PTH;

        return plated;
    };

    std::map<std::tuple<std::string, std::string, std::string>, LINE> bom;
    std::vector<std::pair<std::string, std::string>>                   cpl;   // ref, row
    int                                                                tht = 0, noBom = 0;
    std::vector<std::string>                                           dnp, excluded, fitted;
    std::map<std::pair<std::string, std::string>, std::vector<std::string>> hand;   // (value, footprint) -> refs

    for( FOOTPRINT* fp : aBoard->Footprints() )
    {
        std::string ref = str( fp->GetReference() );

        if( ref.empty() || ref[0] == '#' )
            continue;

        if( fp->IsBoardOnly() )
            continue;

        if( fp->IsDNP() )
        {
            dnp.push_back( ref );
            continue;
        }

        std::string value = str( fp->GetValue() );
        std::string footprint = str( fp->GetFPID().GetLibItemName().wx_str() );
        std::string lcsc = lcscOf( fp );

        if( !fp->IsExcludedFromBOM() )
        {
            LINE& line = bom[{ value, footprint, lcsc }];
            line.refs.push_back( ref );
            line.value = value;
            line.footprint = footprint;
            line.lcsc = lcsc;
            line.tht = line.tht && throughHole( fp );

            // no LCSC number: nobody at JLCPCB buys it, so it is bought and soldered by hand
            if( lcsc.empty() )
                hand[{ value, footprint }].push_back( ref );
        }
        else
        {
            // not bought, not placed: a CPL row JLCPCB has no BOM line for is an error there
            noBom++;
            excluded.push_back( ref );

            // ...yet wired like a part that is fitted (pads on two or more nets, not a net tie):
            // a test point, hole, fiducial or logo has one net at most
            std::set<int> nets;

            for( PAD* pad : fp->Pads() )
            {
                if( pad->GetNetCode() > 0 )
                    nets.insert( pad->GetNetCode() );
            }

            // through-hole ones (headers, sockets) are usually soldered by hand: left out on purpose
            if( nets.size() >= 2 && !fp->IsNetTie() && !throughHole( fp ) )
                fitted.push_back( ref );

            // a through-hole part left out of the BOM on purpose: bought and soldered by hand (two
            // pin numbers at least: not a mounting hole or a test point)
            std::set<wxString> pins;

            for( PAD* pad : fp->Pads() )
            {
                if( !pad->GetNumber().IsEmpty() )
                    pins.insert( pad->GetNumber() );
            }

            if( throughHole( fp ) && pins.size() >= 2 )
                hand[{ value, footprint }].push_back( ref );

            continue;
        }

        if( fp->IsExcludedFromPosFiles() )
            continue;

        if( throughHole( fp ) )
            tht++;

        // the Gerbers' frame: absolute, Y up
        const VECTOR2I pos = fp->GetPosition();
        double         rot = fp->GetOrientation().AsDegrees();

        // JLCPCB turns a bottom part from its mirror image left to right, KiCad from the one top to
        // bottom (FOOTPRINT::Flip): half a turn and the sense apart. As it is, a part at 0 or 180
        // would be soldered on backwards
        if( fp->IsFlipped() )
            rot = 180.0 - rot;

        rot = std::fmod( std::round( rot * 100 ) / 100, 360.0 );

        if( rot < 0 )
            rot += 360.0;

        char r[16];
        std::snprintf( r, sizeof( r ), "%g", rot == 0 ? 0.0 : rot );   // (no "-0")

        cpl.emplace_back( ref, csv( ref ) + "," + csv( mm( pos.x ) ) + "," + csv( mm( -pos.y ) ) + ","
                                       + csv( fp->IsFlipped() ? "Bottom" : "Top" ) + "," + csv( r ) );
    }

    std::vector<LINE> lines;

    for( auto& [key, line] : bom )
    {
        std::sort( line.refs.begin(), line.refs.end(), refLess );
        lines.push_back( line );
    }

    std::sort( lines.begin(), lines.end(), []( const LINE& a, const LINE& b ) { return refLess( a.refs[0], b.refs[0] ); } );

    std::string bomText = "Comment,Designator,Footprint,LCSC Part #\n";
    int         parts = 0;

    for( const LINE& line : lines )
    {
        std::string refs;

        for( const std::string& ref : line.refs )
            refs += ( refs.empty() ? "" : "," ) + ref;

        bomText += csv( line.value ) + "," + csv( refs ) + "," + csv( line.footprint ) + "," + csv( line.lcsc ) + "\n";
        parts += (int) line.refs.size();

        if( line.lcsc.empty() )
        {
            std::string shortRefs;

            for( size_t i = 0; i < line.refs.size() && i < 6; ++i )
                shortRefs += ( i ? " " : "" ) + line.refs[i];

            if( line.refs.size() > 6 )
                shortRefs += " ...";

            aOut.add_no_lcsc( shortRefs + " (" + line.value + ", " + line.footprint + ")"
                              + ( line.tht ? " through-hole: soldered by hand? exclude_from_bom and exclude_from_pos "
                                             "take it out of the BOM and the CPL"
                                           : "" ) );
        }
    }

    // JLCPCB's part classes from the parts index: an extended part type costs a setup (feeder
    // loading) fee each; basic and preferred ones do not
    {
        // one part type per LCSC number (two BOM lines can share one: banana sockets of two colours
        // whose values differ); a type is through-hole when all its parts are
        struct TYPE
        {
            std::vector<std::string> refs;
            bool                     tht = true;
        };

        std::map<std::string, TYPE> types;

        for( const LINE& line : lines )
        {
            if( line.lcsc.empty() )
                continue;

            TYPE& ty = types[line.lcsc];
            ty.refs.insert( ty.refs.end(), line.refs.begin(), line.refs.end() );
            ty.tht = ty.tht && line.tht;
        }

        std::map<std::string, std::vector<std::string>> byKind;      // SMT: kind -> "C123 (R5 R6)"
        std::vector<std::string>                         thtExtended;
        std::string                                      date;
        int                                              known = 0, unknown = 0;

        for( auto& [lcsc, ty] : types )
        {
            kicadd::lcsc::INDEX_ENTRY e;

            if( !kicadd::lcsc::IndexEntry( lcsc, e ) )
            {
                unknown++;
                continue;
            }

            known++;
            date = e.date;
            std::sort( ty.refs.begin(), ty.refs.end(), refLess );
            std::string refs;

            for( size_t i = 0; i < ty.refs.size() && i < 3; ++i )
                refs += ( i ? " " : "" ) + ty.refs[i];

            const std::string item = lcsc + " (" + refs + ( ty.refs.size() > 3 ? " ..." : "" ) + ")";

            if( ty.tht )
            {
                if( e.kind == "extended" )
                    thtExtended.push_back( item );
            }
            else
            {
                byKind[e.kind].push_back( item );
            }
        }

        if( known )
        {
            std::string t = "JLCPCB part classes (parts index " + date + "), SMT part types: "
                            + std::to_string( byKind["basic"].size() ) + " basic, "
                            + std::to_string( byKind["preferred"].size() ) + " preferred, "
                            + std::to_string( byKind["extended"].size() ) + " extended";

            if( unknown )
                t += ", " + std::to_string( unknown ) + " not in the index (out of stock?)";

            if( !byKind["extended"].empty() )
            {
                t += ". Each extended type costs a setup fee (about US$3 at JLCPCB's rates of late 2026: ~US$"
                     + std::to_string( 3 * byKind["extended"].size() ) + " here); lcsc_search basic_only finds basic "
                     "parts of the same spec. Extended:";

                for( size_t i = 0; i < byKind["extended"].size() && i < 12; ++i )
                    t += " " + byKind["extended"][i];

                if( byKind["extended"].size() > 12 )
                    t += " ... (" + std::to_string( byKind["extended"].size() - 12 ) + " more)";
            }

            if( !thtExtended.empty() )
            {
                t += ". Through-hole extended types, not counted (a fee only if JLCPCB solders them too):";

                for( size_t i = 0; i < thtExtended.size() && i < 8; ++i )
                    t += " " + thtExtended[i];

                if( thtExtended.size() > 8 )
                    t += " ...";
            }

            aOut.add_notes( t );
        }
    }

    std::sort( cpl.begin(), cpl.end(), []( const auto& a, const auto& b ) { return refLess( a.first, b.first ); } );
    std::string cplText = "Designator,Mid X,Mid Y,Layer,Rotation\n";

    for( const auto& [ref, row] : cpl )
        cplText += row + "\n";

    wxFileName bomFile = base, cplFile = base;
    bomFile.SetPath( aDir );
    bomFile.SetName( base.GetName() + wxS( "-bom" ) );
    bomFile.SetExt( wxS( "csv" ) );
    cplFile.SetPath( aDir );
    cplFile.SetName( base.GetName() + wxS( "-cpl" ) );
    cplFile.SetExt( wxS( "csv" ) );

    if( !writeText( bomFile.GetFullPath(), bomText ) || !writeText( cplFile.GetFullPath(), cplText ) )
    {
        aError = "cannot write the BOM / CPL in " + str( aDir );
        return false;
    }

    // what to buy and solder yourself: parts without an LCSC number, and through-hole parts left
    // out of the BOM (DNP ones are not fitted at all)
    if( !hand.empty() )
    {
        std::vector<std::pair<std::vector<std::string>, std::pair<std::string, std::string>>> rows;

        for( auto& [key, refs] : hand )
        {
            std::sort( refs.begin(), refs.end(), refLess );
            rows.emplace_back( refs, key );
        }

        std::sort( rows.begin(), rows.end(), []( const auto& a, const auto& b ) { return refLess( a.first[0], b.first[0] ); } );
        std::string text = "Designator,Value,Footprint,Quantity\n";
        int         n = 0;

        for( const auto& [refs, key] : rows )
        {
            std::string list;

            for( const std::string& r : refs )
                list += ( list.empty() ? "" : "," ) + r;

            text += csv( list ) + "," + csv( key.first ) + "," + csv( key.second ) + "," + std::to_string( refs.size() ) + "\n";
            n += (int) refs.size();
        }

        wxFileName handFile = base;
        handFile.SetPath( aDir );
        handFile.SetName( base.GetName() + wxS( "-hand-solder" ) );
        handFile.SetExt( wxS( "csv" ) );

        if( !writeText( handFile.GetFullPath(), text ) )
        {
            aError = "cannot write the hand-solder list in " + str( aDir );
            return false;
        }

        aOut.set_hand_solder( str( handFile.GetFullName() ) );
        aOut.set_hand_parts( n );
    }

    aOut.set_bom( str( bomFile.GetFullName() ) );
    aOut.set_cpl( str( cplFile.GetFullName() ) );
    aOut.set_bom_lines( (int) lines.size() );
    aOut.set_bom_parts( parts );
    aOut.set_placed( (int) cpl.size() );

    // What would go wrong at the assembler: listed first
    for( const std::string& p : FabProblems( aBoard ) )
        aOut.add_problems( p );

    if( tht )
        aOut.add_notes( std::to_string( tht ) + " through-hole part(s) in the CPL: JLCPCB places them only with "
                        "through-hole assembly; remove their rows for SMT only" );

    auto refList = [&]( std::vector<std::string>& aRefs, size_t aMax )
    {
        std::sort( aRefs.begin(), aRefs.end(), refLess );
        std::string list;

        for( size_t k = 0; k < aRefs.size() && k < aMax; ++k )
            list += ( k ? " " : "" ) + aRefs[k];

        return list + ( aRefs.size() > aMax ? " ... (" + std::to_string( aRefs.size() - aMax ) + " more)" : "" );
    };

    if( noBom )
        aOut.add_notes( std::to_string( noBom ) + " part(s) marked 'exclude from BOM' left out of the BOM and the CPL: "
                        + refList( excluded, 12 ) );

    if( !fitted.empty() )
        aOut.add_notes( "check: " + std::to_string( fitted.size() ) + " of them are wired like fitted parts (pads on 2+ nets) "
                        "but are not DNP, so nobody buys or places them: " + refList( fitted, 40 )
                        + "; mark them DNP if they stay empty, else clear exclude_from_bom" );

    if( !dnp.empty() )
    {
        std::sort( dnp.begin(), dnp.end(), refLess );
        std::string list;

        for( size_t k = 0; k < dnp.size() && k < 8; ++k )
            list += ( k ? " " : "" ) + dnp[k];

        aOut.add_notes( std::to_string( dnp.size() ) + " part(s) marked DNP left out of the BOM and the CPL: " + list
                        + ( dnp.size() > 8 ? " ..." : "" ) );
    }

    aOut.add_notes( "CPL: footprint origins, rotations as JLCPCB counts them (a bottom part: 180 - KiCad's). "
                    "Footprints from LCSC / EasyEDA usually start from JLCPCB's angle, other libraries' often do not: "
                    "compare pin 1 in JLCPCB's preview before ordering" );

    // --- the upload: Gerbers + job file + drill in one zip
    if( aZip )
    {
        wxFileName zipFile = base;
        zipFile.SetPath( aDir );
        zipFile.SetName( base.GetName() + wxS( "-gerbers" ) );
        zipFile.SetExt( wxS( "zip" ) );

        wxFFileOutputStream out( zipFile.GetFullPath() );
        wxZipOutputStream   zip( out );

        for( const wxString& f : uploads )
        {
            wxFFileInputStream in( f );

            if( !in.IsOk() || !zip.PutNextEntry( wxFileName( f ).GetFullName() ) )
            {
                aError = "cannot zip " + str( f );
                return false;
            }

            zip.Write( in );
        }

        if( !zip.Close() || !out.Close() )
        {
            aError = "cannot write " + str( zipFile.GetFullPath() );
            return false;
        }

        aOut.set_zip( str( zipFile.GetFullName() ) );
    }

    return true;
}

} // namespace kicadd
