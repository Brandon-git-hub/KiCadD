/*
 * KiCadD MCP - synchronous IPC client for the KiCad API server.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include "ipc_client.h"

#include <algorithm>

#include <chrono>
#include <cstring>
#include <thread>

#include <nng/protocol/reqrep0/req.h>

#include <api/common/envelope.pb.h>

// after the protobuf headers: windows.h makes GetMessage a macro
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

using kiapi::common::ApiRequest;
using kiapi::common::ApiResponse;
using kiapi::common::ApiStatusCode;

namespace kicadd::mcp
{

IPC_CLIENT::IPC_CLIENT( std::string aUrl, int aTimeoutMs, std::string aClientName ) :
        m_url( std::move( aUrl ) ),
        m_timeoutMs( aTimeoutMs ),
        m_clientName( std::move( aClientName ) )
{
}


IPC_CLIENT::~IPC_CLIENT()
{
    if( m_open )
        nng_close( m_socket );
}


bool IPC_CLIENT::Listening( const std::string& aUrl )
{
    // a local socket: only whether it takes a connection, answered by the system. NNG's own dial
    // also waits for the other side's greeting, which a stuck process never sends
    if( aUrl.rfind( "ipc://", 0 ) == 0 )
    {
        const std::string path = aUrl.substr( 6 );

#ifdef _WIN32
        // NNG's name for it; there but every instance taken (a time-out) is listening too
        return WaitNamedPipeA( ( "\\\\.\\pipe\\" + path ).c_str(), 1 ) || GetLastError() == ERROR_SEM_TIMEOUT;
#else
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;

        if( path.empty() || path.size() >= sizeof( addr.sun_path ) )
            return false;

        std::memcpy( addr.sun_path, path.c_str(), path.size() + 1 );
        const int fd = socket( AF_UNIX, SOCK_STREAM, 0 );

        if( fd < 0 )
            return false;

        fcntl( fd, F_SETFD, FD_CLOEXEC );
        fcntl( fd, F_SETFL, O_NONBLOCK );
        const bool there = connect( fd, reinterpret_cast<const sockaddr*>( &addr ), sizeof( addr ) ) == 0 || errno == EAGAIN
                           || errno == EINPROGRESS;
        close( fd );
        return there;
#endif
    }

    nng_socket s = NNG_SOCKET_INITIALIZER;

    if( nng_req0_open( &s ) != 0 )
        return false;

    const int rv = nng_dial( s, aUrl.c_str(), nullptr, 0 );
    nng_close( s );
    return rv == 0;
}


bool IPC_CLIENT::Connect( std::string& aError )
{
    std::lock_guard<std::mutex> lock( m_mutex );

    if( m_open )
        return true;

    if( int rv = nng_req0_open( &m_socket ); rv != 0 )
    {
        aError = std::string( "nng_req0_open: " ) + nng_strerror( rv );
        return false;
    }

    m_open = true;
    nng_socket_set_ms( m_socket, NNG_OPT_RECVTIMEO, m_timeoutMs );
    // A send only waits for a connection (the request itself is tiny): with no KiCadD up
    // (desktop editor not open yet), fail in seconds instead of the long reply timeout.
    nng_socket_set_ms( m_socket, NNG_OPT_SENDTIMEO, std::min( m_timeoutMs, 5000 ) );

    // NNG sends a request again when no reply came for a minute (its default): KiCad would then do a
    // long call (a dense board's route_short, a large DRC) twice. A lost connection still resends.
    nng_socket_set_ms( m_socket, NNG_OPT_REQ_RESENDTIME, NNG_DURATION_INFINITE );

    // Render snapshots of large boards are several MB; NNG's default cap is 1 MB.
    nng_socket_set_size( m_socket, NNG_OPT_RECVMAXSZ, 0 );

    // Non-blocking dial: the daemon may start after us; NNG keeps retrying in the background.
    if( int rv = nng_dial( m_socket, m_url.c_str(), nullptr, NNG_FLAG_NONBLOCK ); rv != 0 )
    {
        aError = "nng_dial " + m_url + ": " + nng_strerror( rv );
        return false;
    }

    return true;
}


bool IPC_CLIENT::Call( const google::protobuf::Message& aRequest, google::protobuf::Message& aResponse,
                       std::string& aError, bool aWaitBusy )
{
    ApiRequest envelope;
    envelope.mutable_header()->set_client_name( m_clientName );
    envelope.mutable_message()->PackFrom( aRequest );
    const std::string wire = envelope.SerializeAsString();

    std::lock_guard<std::mutex> lock( m_mutex );

    if( !m_open )
    {
        aError = "IPC client not connected";
        return false;
    }

    // Nothing there and never was: said now, not after the send's 5 s (a first call before
    // launch_kicad). Once KiCad has answered, a lost connection is waited for as before.
    if( !m_answered && !Listening( m_url ) )
    {
        aError = "no KiCad is running here yet: launch_kicad starts one (mode server: no window; or desktop), then call "
                 "this again (socket " + m_url + ")";
        return false;
    }

    constexpr int MAX_ATTEMPTS = 50;   // ~10 s of NOT_READY/BUSY (board still loading, task)

    std::string lastBusy;

    for( int attempt = 0; attempt < MAX_ATTEMPTS; ++attempt )
    {
        if( int rv = nng_send( m_socket, const_cast<char*>( wire.data() ), wire.size(), 0 ); rv != 0 )
        {
            aError = std::string( "send to KiCad failed: " ) + nng_strerror( rv )
                     + " (is KiCadD running? desktop: pcbnew with a board open; server: kicad-cli api-server; launch_kicad starts one; socket " + m_url + ")";
            return false;
        }

        char*  buf = nullptr;
        size_t size = 0;

        if( int rv = nng_recv( m_socket, &buf, &size, NNG_FLAG_ALLOC ); rv != 0 )
        {
            aError = std::string( "receive from KiCad failed: " ) + nng_strerror( rv );
            return false;
        }

        m_answered = true;
        ApiResponse reply;
        bool        parsed = reply.ParseFromArray( buf, static_cast<int>( size ) );
        nng_free( buf, size );

        if( !parsed )
        {
            aError = "could not parse KiCad API response";
            return false;
        }

        ApiStatusCode status = reply.status().status();

        // the user's pause (Co-pilot panel) is not waited out: it lasts until the user resumes
        if( ( status == ApiStatusCode::AS_NOT_READY || status == ApiStatusCode::AS_BUSY )
            && !reply.status().error_message().starts_with( "paused:" ) && aWaitBusy )
        {
            lastBusy = reply.status().error_message();
            std::this_thread::sleep_for( std::chrono::milliseconds( 200 ) );
            continue;
        }

        if( status != ApiStatusCode::AS_OK )
        {
            aError = kiapi::common::ApiStatusCode_Name( status );

            if( !reply.status().error_message().empty() )
                aError += ": " + reply.status().error_message();

            if( status == ApiStatusCode::AS_UNHANDLED
                && aRequest.GetDescriptor()->full_name().starts_with( "kicadd.schematic." ) )
            {
                aError += " (nothing here handles KiCadD schematic requests: no Schematic Editor is open in this "
                          "KiCad. A PCB Editor started on its own serves only board tools; launch_kicad desktop with the "
                          "project (.kicad_pro) opens both editors)";
            }
            else if( status == ApiStatusCode::AS_UNHANDLED
                     && aRequest.GetDescriptor()->full_name().starts_with( "kicadd." ) )
            {
                aError += " (nothing here handles KiCadD requests: open the board in the PCB Editor "
                          "window; the KiCad project window alone does not serve them. A stock "
                          "KiCad, or a KiCadD older than the M2 desktop co-pilot (v0.1.0-alpha.1), "
                          "also gives this)";
            }

            return false;
        }

        if( !reply.message().UnpackTo( &aResponse ) )
        {
            aError = "unexpected response type " + reply.message().type_url();
            return false;
        }

        return true;
    }

    aError = "KiCad stayed busy / not ready for 10 s"
             + ( lastBusy.empty() ? std::string() : " (" + lastBusy + ")" )
             + "; try again once the user has finished";
    return false;
}

} // namespace kicadd::mcp
