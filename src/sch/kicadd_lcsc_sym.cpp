/*
 * KiCadD M4b: LCSC part -> KiCad schematic symbol.
 *
 * Lives in the eeschema kiface and is reached from pcbnew (where lcsc_fetch runs) through
 * KIFACE_KICADD_LCSC_SYMBOL. Reads the cached EasyEDA component answer (the same file the
 * footprint comes from), converts the symbol with KiCad's EasyEDA Standard parser
 * (eeschema/sch_io/easyeda) and saves it into a .kicad_sym library.
 *
 * Request (JSON):  {"source": "<cached C....json>", "library": "<.../lcsc.kicad_sym>",
 *                   "lcsc": "C8734", "footprint": "LCSC:<package>", "datasheet": "<url>",
 *                   "description": "...",
 *                   "keywords": "...", "attribution": "..."}
 * Answer (JSON):   {"ok": true, "name": "<symbol>", "reference": "U", "units": 1,
 *                   "pins": ["1", "2", ...]}   or   {"ok": false, "error": "..."}
 *
 * Source data: JLCEDA/EasyEDA Official Library, https://lceda.cn/ , https://easyeda.com .
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include <lib_symbol.h>
#include <sch_field.h>
#include <sch_pin.h>
#include <lib_id.h>
#include <ki_exception.h>
#include <richio.h>
#include <sch_io/easyeda/sch_easyeda_parser.h>
#include <sch_io/kicad_sexpr/sch_io_kicad_sexpr.h>

#include <json_common.h>

#include <wx/arrstr.h>
#include <wx/ffile.h>
#include <wx/filename.h>

#include <algorithm>
#include <map>
#include <memory>
#include <regex>
#include <set>

using json = nlohmann::json;

namespace
{

wxString wx( const std::string& s )
{
    return wxString::FromUTF8( s );
}


std::string jstr( const json& aObj, const char* aKey )
{
    auto it = aObj.find( aKey );

    if( it == aObj.end() || it->is_null() )
        return {};

    return it->is_string() ? it->get<std::string>() : it->dump();
}


double jnum( const json& aObj, const char* aKey )
{
    auto it = aObj.find( aKey );

    if( it == aObj.end() )
        return 0;

    if( it->is_number() )
        return it->get<double>();

    if( it->is_string() )
    {
        double v = 0;
        wx( it->get<std::string>() ).ToCDouble( &v );
        return v;
    }

    return 0;
}


/// An EasyEDA symbol document (head + shape), sometimes still a JSON string.
json symbolDoc( const json& aDataStr )
{
    if( aDataStr.is_string() )
        return json::parse( aDataStr.get<std::string>(), nullptr, false );

    return aDataStr;
}


/// One EasyEDA symbol document -> a LIB_SYMBOL (single unit, items in unit 0 or 1).
std::unique_ptr<LIB_SYMBOL> parseDoc( SCH_EASYEDA_PARSER& aParser, const json& aDoc )
{
    if( !aDoc.is_object() || !aDoc.contains( "head" ) || !aDoc.contains( "shape" ) )
        return nullptr;

    const json& head = aDoc["head"];
    std::map<wxString, wxString> params;

    if( auto cp = head.find( "c_para" ); cp != head.end() && cp->is_object() )
    {
        for( auto& [k, v] : cp->items() )
            params[wx( k )] = v.is_string() ? wx( v.get<std::string>() ) : wx( v.dump() );
    }

    wxArrayString shapes;

    for( const json& s : aDoc["shape"] )
    {
        if( s.is_string() )
            shapes.Add( wx( s.get<std::string>() ) );
    }

    VECTOR2D origin( jnum( head, "x" ), jnum( head, "y" ) );
    return std::unique_ptr<LIB_SYMBOL>( aParser.ParseSymbol( origin, params, shapes ) );
}


wxString answer( const json& aJs )
{
    return wx( aJs.dump() );
}


wxString fail( const std::string& aError )
{
    return answer( json{ { "ok", false }, { "error", aError } } );
}


void setUserField( LIB_SYMBOL& aSym, const wxString& aName, const wxString& aValue, bool aVisible )
{
    SCH_FIELD* f = aSym.GetField( aName );

    if( !f )
    {
        f = new SCH_FIELD( &aSym, FIELD_T::USER, aName );
        aSym.AddField( f );
    }

    f->SetText( aValue );
    f->SetVisible( aVisible );
}

} // namespace


wxString KicaddLcscSymbol( const wxString& aRequest )
{
    json req = json::parse( aRequest.ToStdString( wxConvUTF8 ), nullptr, false );

    if( req.is_discarded() || !req.is_object() )
        return fail( "bad request" );

    const std::string source = jstr( req, "source" );
    const std::string library = jstr( req, "library" );
    const std::string lcsc = jstr( req, "lcsc" );

    std::string body;

    {
        wxFFile f( wx( source ), wxS( "rb" ) );

        if( !f.IsOpened() )
            return fail( "cannot read " + source );

        wxString content;
        f.ReadAll( &content, wxConvUTF8 );
        body = content.ToStdString( wxConvUTF8 );
    }

    json doc = json::parse( body, nullptr, false );

    if( doc.is_discarded() || !doc.contains( "result" ) || !doc["result"].is_object() )
        return fail( lcsc + ": the cached EasyEDA answer is not a part" );

    const json& result = doc["result"];

    try
    {
        SCH_EASYEDA_PARSER parser( nullptr, nullptr, nullptr );

        // Multi-unit parts (e.g. a dual op-amp) come as subparts, one symbol document per unit;
        // everything else is the one document in dataStr.
        std::vector<json> unitDocs;

        if( auto sp = result.find( "subparts" ); sp != result.end() && sp->is_array() && !sp->empty() )
        {
            for( const json& sub : *sp )
            {
                if( sub.is_object() && sub.contains( "dataStr" ) )
                    unitDocs.push_back( symbolDoc( sub["dataStr"] ) );
            }
        }

        if( unitDocs.empty() && result.contains( "dataStr" ) )
            unitDocs.push_back( symbolDoc( result["dataStr"] ) );

        if( unitDocs.empty() )
            return fail( lcsc + " has no schematic symbol in the EasyEDA library" );

        std::unique_ptr<LIB_SYMBOL> sym = parseDoc( parser, unitDocs[0] );

        if( !sym )
            return fail( lcsc + ": the EasyEDA symbol could not be read" );

        if( unitDocs.size() > 1 )
        {
            // Unit 1 is what the first document drew; units 2.. are copied in from the others.
            for( SCH_ITEM& item : sym->GetDrawItems() )
                item.SetUnit( 1 );

            sym->SetUnitCount( (int) unitDocs.size(), false );

            for( size_t u = 1; u < unitDocs.size(); ++u )
            {
                std::unique_ptr<LIB_SYMBOL> other = parseDoc( parser, unitDocs[u] );

                if( !other )
                    return fail( lcsc + ": unit " + std::to_string( u + 1 ) + " could not be read" );

                for( SCH_ITEM& item : other->GetDrawItems() )
                {
                    if( item.Type() == SCH_FIELD_T )
                        continue;

                    SCH_ITEM* copy = static_cast<SCH_ITEM*>( item.Clone() );
                    copy->SetParent( sym.get() );
                    copy->SetUnit( (int) u + 1 );
                    sym->AddDrawItem( copy, false );
                }
            }

            sym->GetDrawItems().sort();
        }

        // Name: the part title (what EasyEDA calls the symbol), made safe for a LIB_ID.
        wxString title = wx( jstr( result, "title" ) );

        if( title.IsEmpty() )
            title = sym->GetName();

        wxString name = wx( LIB_ID::FixIllegalChars( UTF8( title ), true ).c_str() );

        // Clear reference numbers: "U?" -> "U"
        wxString ref;

        for( wxUniChar c : sym->GetReferenceField().GetText() )
        {
            if( wxIsdigit( c ) || c == '?' )
                break;

            ref << c;
        }

        if( ref.IsEmpty() )
            ref = wxS( "U" );

        sym->GetReferenceField().SetText( ref );

        // EasyEDA leaves the pins of passives "unspecified" or, as often, "input" (C25804): pins
        // of resistors, capacitors, inductors, ferrites, fuses, crystals and diodes are passive,
        // as in KiCad's own libraries, unless the symbol gives one of them a real direction.
        static const std::set<wxString> passives = { wxS( "R" ), wxS( "C" ), wxS( "L" ), wxS( "FB" ), wxS( "F" ),
                                                     wxS( "Y" ), wxS( "X" ), wxS( "D" ), wxS( "LED" ), wxS( "RN" ),
                                                     wxS( "RV" ), wxS( "TH" ), wxS( "VR" ) };
        std::vector<SCH_PIN*> symPins = sym->GetGraphicalPins();

        if( passives.count( ref.Upper() ) && !symPins.empty()
            && std::all_of( symPins.begin(), symPins.end(),
                            []( const SCH_PIN* p )
                            {
                                return p->GetType() == ELECTRICAL_PINTYPE::PT_UNSPECIFIED
                                       || p->GetType() == ELECTRICAL_PINTYPE::PT_INPUT;
                            } ) )
        {
            for( SCH_PIN* pin : symPins )
                pin->SetType( ELECTRICAL_PINTYPE::PT_PASSIVE );
        }

        // EasyEDA leaves most pins of ICs and connectors "unspecified": ERC then warns on every
        // net, and nothing knows an IC's supply pins. Typed from the pin names, conservatively
        // (a wrong power_out or input would make false ERC errors): connectors passive; ground
        // and supply-in names power_in; a regulator's / switch's output and an IC's own
        // regulator outputs (VD33_O, 3V3_OUT) power_out; everything else passive. Only the
        // pins the data left unspecified; a type it gives is kept.
        std::string pinTypes;

        if( !passives.count( ref.Upper() ) && !symPins.empty() )
        {

            static const std::regex ground( R"(^(A|D|P|S|SIG|PWR)?(GND|VSS|VEE)[A-Z]?\d*(_?\d+)?$)" );
            static const std::regex supplyIn(
                    R"(^(A|D|P|IO)?(VCC|VDD|VIN|VBAT|VDDIO|VCCIO|VDDA|VDDD|VCCA|VPP|VM|VS)[A-Z]?\d*(_?(IO|A|D|PLL|CORE|\d+))?$|^V(DD|CC)\d+$|^V[+-]$)" );
            // VD33, VD18, VD_PLL, VDD_1V8, VCC3V3, VDD33_USB: a supply prefix with a voltage or a
            // domain word (FE2.1 / USB2517 left theirs unchecked as passive)
            static const std::string tok = R"((\d+V?\d*|\d*V\d+|PLL|IO|CORE|A|D|OSC|USB|PHY|REF|RTC|BAT|ANA|DIG|HV|LV))";
            static const std::regex  supplyIn2( "^(A|D|P|IO)?V(D|DD|CC)_?" + tok + "(_?" + tok + ")*$" );
            // a rail an IC often makes itself (core / PLL / 1.8 V): if only a capacitor is on it,
            // ERC wants a driver for the power_in pin
            static const std::regex  supplyPrefix( R"(^(A|D|P)?V(D|DD|CC))" );   // not VS_PLL (a ground)
            static const std::regex  internalRail( R"((^|[^0-9])(18|1V8|12|1V2|11|1V1|09|0V9)([^0-9]|$)|PLL|CORE)" );
            static const std::regex regOut( R"(^(V?OUT\d?|VO\d?)$)" );
            static const std::regex ownRegOut(
                    R"(^(V(DD|CC|D)?\d+V?\d*|\d+V\d*|REG)_?O(UT)?$|^VREG_?V?OUT\d?$)" );   // VD33_O, VDD18_OUT, 3V3_OUT, REGOUT, VREG_VOUT
            // a block's supply: USB_VDD, ADC_AVDD, PLL_VDDA; an on-chip regulator's input: VREG_IN, VREG_VIN
            static const std::regex supplyIn3( R"(^[A-Z][A-Z0-9]*_(A|D|IO)?V(DD|CC)[A-Z0-9]*$|^VREG_?V?(IN|DD)\d?$)" );

            // the part's category is in the EasyEDA answer's tags ("Linear Voltage Regulators (LDO)")
            std::string desc = jstr( req, "description" ) + " " + jstr( req, "keywords" );

            if( result.contains( "tags" ) && result["tags"].is_array() )
            {
                for( const json& tag : result["tags"] )
                {
                    if( tag.is_string() )
                        desc += " " + tag.get<std::string>();
                }
            }

            std::transform( desc.begin(), desc.end(), desc.begin(), ::toupper );

            // the parts index's class, for the parts EasyEDA gives none (its "USB Converters" are hubs, and
            // a D/A converter's VOUT is no supply: only what makes or switches a supply)
            std::string cls = jstr( req, "class" );
            std::transform( cls.begin(), cls.end(), cls.begin(), ::toupper );

            const bool regulator = std::regex_search( cls, std::regex( "VOLTAGE REGULATOR|LDO|DC-DC|POWER DISTRIBUTION" ) )
                                   || std::regex_search( desc, std::regex( R"(REGULATOR|LDO|DC-DC|BUCK|BOOST|CONVERTER|LOAD SWITCH|POWER SWITCH|DISTRIBUTION|POWER MANAGEMENT)" ) );

            // a connector by its reference ("J", "USBC") or its category ("USB Connectors")
            static const std::set<wxString> connectors = { wxS( "J" ), wxS( "CN" ), wxS( "P" ), wxS( "USB" ), wxS( "USBC" ),
                                                           wxS( "CON" ), wxS( "CONN" ), wxS( "JP" ), wxS( "H" ), wxS( "SW" ),
                                                           wxS( "K" ) };
            const bool connector = connectors.count( ref.Upper() ) > 0 || desc.find( "CONNECTOR" ) != std::string::npos;

            auto clean = []( const wxString& aName )
            {
                std::string s;

                for( wxUniChar c : aName.Upper() )
                {
                    if( c != '~' && c != '{' && c != '}' && c != ' ' )
                        s += (char) c;
                }

                return s;
            };

            const bool hasIn = std::any_of( symPins.begin(), symPins.end(), [&]( const SCH_PIN* p )
                                            {
                                                std::string n = clean( p->GetName() );
                                                return n == "VIN" || n == "IN" || std::regex_match( n, supplyIn );
                                            } );

            std::map<std::string, int> count;
            std::vector<std::string>   internal;   // power_in pins that may be the IC's own rails
            std::vector<std::string>   outNames, sharedOut;   // power_out names; their repeats left passive
            std::map<std::string, std::pair<std::string, int>> retyped;   // bidirectional by the data, a supply by name

            for( SCH_PIN* pin : symPins )
            {
                // unspecified: typed by its name; bidirectional (EasyEDA's default for an IC's
                // pins, RP2040's IOVDD / DVDD / VREG_*): only a supply's name changes it, so the
                // decoupling check, ir_drop and ERC see it
                const bool bidi = pin->GetType() == ELECTRICAL_PINTYPE::PT_BIDI;

                if( pin->GetType() != ELECTRICAL_PINTYPE::PT_UNSPECIFIED && !bidi )
                    continue;

                const std::string  n = clean( pin->GetName() );
                ELECTRICAL_PINTYPE t = ELECTRICAL_PINTYPE::PT_PASSIVE;

                // "VDD/VDDA", "VSS/VSSA": one pin with two names, either one tells
                std::vector<std::string> names;

                for( size_t from = 0;; )
                {
                    const size_t slash = n.find( '/', from );
                    names.push_back( n.substr( from, slash == std::string::npos ? std::string::npos : slash - from ) );

                    if( slash == std::string::npos )
                        break;

                    from = slash + 1;
                }

                auto anyMatch = [&]( const std::regex& aRe )
                {
                    return std::any_of( names.begin(), names.end(),
                                        [&]( const std::string& x ) { return !x.empty() && std::regex_match( x, aRe ); } );
                };

                if( !connector )
                {
                    if( anyMatch( ground ) || anyMatch( supplyIn ) || anyMatch( supplyIn2 ) || anyMatch( supplyIn3 )
                        || ( regulator && n == "IN" ) )
                    {
                        t = ELECTRICAL_PINTYPE::PT_POWER_IN;

                        if( !regulator && std::regex_search( n, supplyPrefix ) && std::regex_search( n, internalRail )
                            && std::count_if( symPins.begin(), symPins.end(),
                                              [&]( const SCH_PIN* q ) { return clean( q->GetName() ) == n; } ) == 1
                            && std::find( internal.begin(), internal.end(), n ) == internal.end() )
                        {
                            internal.push_back( n );
                        }
                    }
                    else if( std::regex_match( n, ownRegOut ) || ( regulator && hasIn && std::regex_match( n, regOut ) ) )
                    {
                        // the same output on two pins (an AMS1117's VOUT and its tab): one
                        // power_out, the rest passive; two power outputs on a net are an ERC error
                        if( std::find( outNames.begin(), outNames.end(), n ) == outNames.end() )
                        {
                            outNames.push_back( n );
                            t = ELECTRICAL_PINTYPE::PT_POWER_OUT;
                        }
                        else
                        {
                            sharedOut.push_back( n + " (pin " + pin->GetNumber().ToStdString() + ")" );
                        }
                    }
                }

                if( bidi )
                {
                    if( t == ELECTRICAL_PINTYPE::PT_PASSIVE )
                        continue;   // not a supply: as the data has it

                    auto& r = retyped[n];
                    r.first = t == ELECTRICAL_PINTYPE::PT_POWER_IN ? "power_in" : "power_out";
                    r.second++;
                    pin->SetType( t );
                    continue;
                }

                pin->SetType( t );
                count[t == ELECTRICAL_PINTYPE::PT_POWER_IN    ? "power_in"
                      : t == ELECTRICAL_PINTYPE::PT_POWER_OUT ? "power_out"
                                                              : "passive"]++;
            }

            for( const auto& [k, v] : count )
                pinTypes += ( pinTypes.empty() ? "" : ", " ) + std::to_string( v ) + " " + k;

            if( !pinTypes.empty() )
                pinTypes = "pin types inferred from their names (the data left them unspecified): " + pinTypes
                           + ( connector ? " (a connector: all passive)" : "" );

            if( !retyped.empty() )
            {
                std::string names;

                for( const auto& [n, r] : retyped )
                    names += ( names.empty() ? "" : ", " ) + n + ( r.second > 1 ? " x" + std::to_string( r.second ) : "" )
                             + " " + r.first;

                pinTypes += std::string( pinTypes.empty() ? "" : "; " )
                            + "supply pins the data typed bidirectional, typed by their names: " + names;
            }

            if( !sharedOut.empty() )
            {
                std::string names;

                for( const std::string& n : sharedOut )
                    names += ( names.empty() ? "" : ", " ) + n;

                pinTypes += "; " + names + " passive: the same output as a power_out pin (two power outputs on one "
                            "net are an ERC error)";
            }

            if( !internal.empty() )
            {
                std::string names;

                for( const std::string& n : internal )
                    names += ( names.empty() ? "" : ", " ) + n;

                pinTypes += "; " + names + " typed power_in: if the IC makes that rail itself (only a "
                            "capacitor on it), put a PWR_FLAG on its net for ERC";
            }
        }

        // the agent's own pin types (lcsc_fetch pin_types), by number or name, over the inferred ones
        if( req.contains( "pin_types_set" ) && req["pin_types_set"].is_object() )
        {
            static const std::map<std::string, ELECTRICAL_PINTYPE> kinds = {
                { "input", ELECTRICAL_PINTYPE::PT_INPUT },           { "output", ELECTRICAL_PINTYPE::PT_OUTPUT },
                { "bidirectional", ELECTRICAL_PINTYPE::PT_BIDI },    { "tri_state", ELECTRICAL_PINTYPE::PT_TRISTATE },
                { "passive", ELECTRICAL_PINTYPE::PT_PASSIVE },       { "free", ELECTRICAL_PINTYPE::PT_NIC },
                { "unspecified", ELECTRICAL_PINTYPE::PT_UNSPECIFIED }, { "power_in", ELECTRICAL_PINTYPE::PT_POWER_IN },
                { "power_out", ELECTRICAL_PINTYPE::PT_POWER_OUT },   { "open_collector", ELECTRICAL_PINTYPE::PT_OPENCOLLECTOR },
                { "open_emitter", ELECTRICAL_PINTYPE::PT_OPENEMITTER }, { "no_connect", ELECTRICAL_PINTYPE::PT_NC } };
            std::string set, missing;

            for( const auto& [key, type] : req["pin_types_set"].items() )
            {
                auto kind = type.is_string() ? kinds.find( type.get<std::string>() ) : kinds.end();

                if( kind == kinds.end() )
                    return fail( "pin_types " + key + ": a type is input, output, bidirectional, tri_state, passive, "
                                 "free, unspecified, power_in, power_out, open_collector, open_emitter or no_connect" );

                int n = 0;

                for( SCH_PIN* pin : sym->GetGraphicalPins( 0, 0 ) )
                {
                    if( pin->GetNumber().ToStdString( wxConvUTF8 ) == key
                        || pin->GetName().Upper().ToStdString( wxConvUTF8 ) == wxString::FromUTF8( key ).Upper().ToStdString( wxConvUTF8 ) )
                    {
                        pin->SetType( kind->second );
                        n++;
                    }
                }

                if( n )
                    set += ( set.empty() ? "" : ", " ) + key + ( n > 1 ? " x" + std::to_string( n ) : "" ) + " " + kind->first;
                else
                    missing += ( missing.empty() ? "" : ", " ) + key;
            }

            if( !missing.empty() )
                return fail( "pin_types: no pin numbered or named " + missing + " on " + name.ToStdString( wxConvUTF8 ) );

            pinTypes += std::string( pinTypes.empty() ? "" : "; " ) + "pin types set as asked: " + set
                        + " (symbols already on the schematic keep their copy: sch_delete and sch_add_part them again)";
        }

        // A different part may already use this name in the library: keep both.
        SCH_IO_KICAD_SEXPR io;
        wxString           libPath = wx( library );

        if( !wxFileName::FileExists( libPath ) )
            io.CreateLibrary( libPath );

        // LoadSymbol hands out the plugin cache's own copy: look, don't delete
        if( const LIB_SYMBOL* old = io.LoadSymbol( libPath, name ) )
        {
            const SCH_FIELD* f = old->GetField( wxS( "LCSC" ) );

            if( f && f->GetText() != wx( lcsc ) )
                name << wxS( "_" ) << wx( lcsc );
        }

        sym->SetName( name );
        sym->SetLibId( LIB_ID( wxS( "LCSC" ), name ) );
        // A passive's value is what it is called on a schematic ("10k", "100nF"), not its
        // manufacturer part number; EasyEDA has it as the "Value" parameter.
        wxString value = title;

        if( passives.count( ref.Upper() ) )
        {
            const json& head = unitDocs[0]["head"];

            if( auto cp = head.find( "c_para" ); cp != head.end() && cp->is_object() )
            {
                wxString v = wx( jstr( *cp, "Value" ) ).Strip( wxString::both );
                v.Replace( wxString::FromUTF8( "\xce\xa9" ), wxEmptyString );       // 10kΩ -> 10k
                v.Replace( wxString::FromUTF8( "\xe2\x84\xa6" ), wxEmptyString );   // (ohm sign)

                if( !v.IsEmpty() )
                    value = v;
            }
        }

        sym->GetValueField().SetText( value );
        sym->GetFootprintField().SetText( wx( jstr( req, "footprint" ) ) );
        sym->GetFootprintField().SetVisible( false );

        for( SCH_FIELD* ds = sym->GetField( wxS( "Datasheet" ) ); ds && ds->GetId() != FIELD_T::DATASHEET;
             ds = nullptr )
        {
            // the parser may keep EasyEDA's "link" as a user field; KiCad has its own
            sym->GetDatasheetField().SetText( ds->GetText() );
            sym->RemoveField( ds );
        }

        if( std::string ds = jstr( req, "datasheet" ); !ds.empty() )
            sym->GetDatasheetField().SetText( wx( ds ) );

        // The parser leaves Reference and Value at the origin, on top of the body: put them
        // above and below it, left aligned, like KiCad's own library does.
        BOX2I body = sym->GetBodyAndPinsBoundingBox();
        int   gap = schIUScale.MilsToIU( 50 );

        for( auto [field, y] : { std::pair{ &sym->GetReferenceField(), body.GetTop() - gap },
                                 std::pair{ &sym->GetValueField(), body.GetBottom() + gap } } )
        {
            field->SetPosition( VECTOR2I( body.GetLeft(), y ) );
            field->SetHorizJustify( GR_TEXT_H_ALIGN_LEFT );
            field->SetVisible( true );
        }

        sym->SetDescription( wx( jstr( req, "description" ) ) );
        sym->SetKeyWords( wx( jstr( req, "keywords" ) ) );
        setUserField( *sym, wxS( "LCSC" ), wx( lcsc ), false );
        setUserField( *sym, wxS( "Source" ), wx( jstr( req, "attribution" ) ), false );

        // This part is in the project's library already, and that copy differs from what the
        // data gives: edited in the project (pins renamed, a body redrawn). Kept, unless asked to
        // replace it (refresh, or pin types set now).
        const bool replace = req.value( "replace", false ) || req.contains( "pin_types_set" );
        const LIB_SYMBOL* kept = nullptr;

        if( const LIB_SYMBOL* old = io.LoadSymbol( libPath, name ); old && !replace )
        {
            const SCH_FIELD* f = old->GetField( wxS( "LCSC" ) );

            if( f && f->GetText() == wx( lcsc ) )
            {
                STRING_FORMATTER was, now;
                SCH_IO_KICAD_SEXPR::FormatLibSymbol( const_cast<LIB_SYMBOL*>( old ), was );
                SCH_IO_KICAD_SEXPR::FormatLibSymbol( sym.get(), now );

                if( was.GetString() != now.GetString() )
                    kept = old;
            }
        }

        const LIB_SYMBOL* placed = kept ? kept : sym.get();

        std::set<wxString> pinSet;
        json               pinNames = json::object();

        for( SCH_PIN* pin : const_cast<LIB_SYMBOL*>( placed )->GetGraphicalPins( 0, 0 ) )
        {
            pinSet.insert( pin->GetNumber() );
            pinNames[pin->GetNumber().ToStdString( wxConvUTF8 )] = pin->GetName().ToStdString( wxConvUTF8 );
        }

        json pins = json::array();

        for( const wxString& p : pinSet )
            pins.push_back( p.ToStdString( wxConvUTF8 ) );

        json out = { { "ok", true },
                     { "name", name.ToStdString( wxConvUTF8 ) },
                     { "reference", kept ? kept->GetReferenceField().GetText().ToStdString( wxConvUTF8 )
                                         : ref.ToStdString( wxConvUTF8 ) },
                     { "units", placed->GetUnitCount() },
                     { "pins", pins },
                     { "pin_types", pinTypes },
                     { "pin_names", pinNames } };

        if( kept )
        {
            out["kept"] = true;

            if( const SCH_FIELD* f = kept->GetField( wxS( "Source" ) ) )
                out["source"] = f->GetText().ToStdString( wxConvUTF8 );

            return answer( out );
        }

        io.SaveSymbol( libPath, std::move( sym ) );
        return answer( out );
    }
    catch( const IO_ERROR& e )
    {
        return fail( lcsc + ": symbol conversion failed: " + e.What().ToStdString( wxConvUTF8 ) );
    }
    catch( const std::exception& e )
    {
        return fail( lcsc + ": symbol conversion failed: " + e.what() );
    }
}
