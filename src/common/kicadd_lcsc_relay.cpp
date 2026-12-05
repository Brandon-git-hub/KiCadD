/*
 * KiCadD: the API server's own LcscSearch handler (see kicadd_lcsc_relay.h).
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include <common/kicadd_lcsc_relay.h>

#include <ki_exception.h>
#include <kiface_services.h>
#include <kiway.h>


namespace
{
ApiResponseStatus relayError( ApiStatusCode aCode, const std::string& aMessage )
{
    ApiResponseStatus e;
    e.set_status( aCode );
    e.set_error_message( aMessage );
    return e;
}
} // namespace


KICADD_LCSC_RELAY::KICADD_LCSC_RELAY( KIWAY* aKiway ) :
        m_kiway( aKiway )
{
    // by type name, not registerHandler: kicommon has no KiCadD protobuf types
    m_handlers["kicadd.board.LcscSearch"] = HANDLER_ENTRY{
        [this]( ApiRequest& aRequest ) -> API_RESULT
        {
            KIFACE_KICADD_LCSC_SEARCH_SERVICE::Type search = nullptr;

            try
            {
                if( m_kiway )
                    search = GetKifaceService<KIFACE_KICADD_LCSC_SEARCH_SERVICE>( m_kiway->KiFACE( KIWAY::FACE_PCB ) );
            }
            catch( const IO_ERROR& e )
            {
                return tl::unexpected( relayError( ApiStatusCode::AS_UNIMPLEMENTED,
                                                   "the PCB module could not be loaded: "
                                                           + e.What().ToStdString( wxConvUTF8 ) ) );
            }

            if( !search )
                return tl::unexpected( relayError( ApiStatusCode::AS_UNIMPLEMENTED, "no parts search in this build" ) );

            std::string out, err;

            // runs on the main thread: the first call downloads the index (seconds); later ones
            // are milliseconds plus the live checks
            if( !search( aRequest.message().value(), out, err ) )
                return tl::unexpected( relayError( ApiStatusCode::AS_BAD_REQUEST, err ) );

            ApiResponse envelope;
            envelope.mutable_status()->set_status( ApiStatusCode::AS_OK );
            envelope.mutable_message()->set_type_url( "type.googleapis.com/kicadd.board.LcscSearchResponse" );
            envelope.mutable_message()->set_value( std::move( out ) );
            return envelope;
        } };
}
