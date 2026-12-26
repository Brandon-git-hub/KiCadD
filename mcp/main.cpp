/*
 * kicadd-mcp: MCP server for a running KiCadD (kicad-cli api-server).
 *
 *   kicadd-mcp --stdio                     the desktop editor (pcbnew) on this machine
 *   kicadd-mcp --socket /path/kicadd.sock --stdio
 *   kicadd-mcp --socket /path/kicadd.sock --http 127.0.0.1:8765 [--token T] [--allow-origin O]
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

#include "ipc_client.h"
#include "mcp_server.h"
#include "plot.h"
#include "tools.h"
#include "transports.h"
#include "web.h"

#include <boost/asio/io_context.hpp>

#ifndef KICADD_VERSION
#define KICADD_VERSION "0.0.0-dev"
#endif

#if defined( _WIN32 )
#include <windows.h>
#endif

using namespace kicadd::mcp;

namespace
{

/// The socket KiCad's GUI serves its API on (KICAD_API_SERVER::StandardSocketPath):
/// <temp dir>/kicad/api.sock, with wx's temp dir rules. On Windows NNG turns the ipc:// path
/// into a named pipe of the same name.
std::string desktopSocket()
{
    // wxFileName::GetTempDir: TMPDIR, TMP, TEMP (each only if that folder exists), then the
    // system default (Windows GetTempPath, which itself reads TMP/TEMP/USERPROFILE)
    std::string dir;
#if defined( __APPLE__ )
    for( const char* v : { "" } )
#else
    for( const char* v : { "TMPDIR", "TMP", "TEMP" } )
#endif
    {
        std::error_code ec;

        if( const char* d = *v ? std::getenv( v ) : nullptr;
            d && *d && std::filesystem::is_directory( d, ec ) )
        {
            dir = d;
            break;
        }
    }

#if defined( _WIN32 )
    const char sep = '\\';

    if( dir.empty() )
    {
        char buf[MAX_PATH + 1];

        if( DWORD n = GetTempPathA( sizeof( buf ), buf ); n > 0 && n < sizeof( buf ) )
            dir.assign( buf, n );
    }
#else
    const char sep = '/';

    if( dir.empty() )
        dir = "/tmp";
#endif

    while( dir.size() > 1 && ( dir.back() == '/' || dir.back() == '\\' ) )
        dir.pop_back();

    return dir + sep + "kicad" + sep + "api.sock";
}


void usage()
{
    std::fprintf( stderr,
                  "usage: kicadd-mcp [--socket PATH] (--stdio | --http [HOST:]PORT)\n"
                  "                  [--path /mcp] [--token TOKEN] [--allow-origin ORIGIN]...\n"
                  "                  [--timeout-ms MS]\n"
                  "  --socket   KiCadD API socket (plain path or ipc:// URL); env KICADD_SOCK;\n"
                  "             default: the desktop editor's socket, %s\n"
                  "  --stdio    MCP over stdin/stdout (spawned by the client, e.g. via ssh)\n"
                  "  --http     MCP Streamable HTTP; binds 127.0.0.1 unless HOST is given\n"
                  "  --token    require Authorization: Bearer TOKEN; env KICADD_MCP_TOKEN\n"
                  "  --trust-loopback  with --token: let peers on 127.0.0.1/::1 in without it\n"
                  "                    (same machine/container, e.g. a local agent or code-server proxy)\n"
                  "  --allow-launch  with --http: let launch_kicad / close_kicad start and stop KiCad\n"
                  "                  (KiCadD's own programs only; always on with --stdio)\n"
                  "  --no-web   don't serve the 2D view (/ and /ws) in --http mode\n"
                  "  --web-root DIR  serve DIR/index.html instead of the embedded page\n"
                  "  --version  print the version and exit\n"
                  "  --tool-docs  print every tool's full description (Markdown) and exit\n",
                  desktopSocket().c_str() );
}

} // namespace


int main( int argc, char** argv )
{
#if defined( _WIN32 )
    // resources/msw/kicadd-mcp.manifest makes UTF-8 the ANSI code page (Windows 10 1903+), so
    // argv, getenv, GetTempPathA, std::filesystem's narrow strings and NNG's pipe names are UTF-8,
    // as in KiCad's own programs. Say so when it did not take: non-ASCII paths would then fail.
    if( GetACP() != CP_UTF8 )
        std::fprintf( stderr, "kicadd-mcp: warning: the ANSI code page is %u, not UTF-8 (Windows older than "
                              "10 1903?): paths and temp folders with non-ASCII names may fail\n", GetACP() );
#endif
    std::string  socket = std::getenv( "KICADD_SOCK" ) ? std::getenv( "KICADD_SOCK" ) : "";
    bool         stdio = false, httpMode = false, allowLaunch = false;
    int          timeoutMs = 120000;
    HTTP_OPTIONS http;

    if( const char* t = std::getenv( "KICADD_MCP_TOKEN" ) )
        http.token = t;

    for( int i = 1; i < argc; ++i )
    {
        std::string a = argv[i];
        auto        next = [&]() -> std::string
        {
            if( i + 1 >= argc )
            {
                usage();
                std::exit( 2 );
            }

            return argv[++i];
        };

        if( a == "--socket" )
            socket = next();
        else if( a == "--stdio" )
            stdio = true;
        else if( a == "--http" )
        {
            httpMode = true;
            std::string hp = next();

            if( size_t colon = hp.rfind( ':' ); colon != std::string::npos )
            {
                http.host = hp.substr( 0, colon );
                hp = hp.substr( colon + 1 );
            }

            http.port = static_cast<unsigned short>( std::stoi( hp ) );
        }
        else if( a == "--path" )
            http.path = next();
        else if( a == "--token" )
            http.token = next();
        else if( a == "--allow-origin" )
            http.allowedOrigins.push_back( next() );
        else if( a == "--trust-loopback" )
            http.trustLoopback = true;
        else if( a == "--allow-launch" )
            allowLaunch = true;
        else if( a == "--no-web" )
            http.web = false;
        else if( a == "--web-root" )
            http.webRoot = next();
        else if( a == "--timeout-ms" )
            timeoutMs = std::stoi( next() );
        else if( a == "--tool-docs" )
        {
            // every tool's full description as Markdown (skills/kicadd/TOOLS.md); nothing is connected
            IPC_CLIENT unused( "ipc:///nonexistent", 1000 );
            std::fputs( ToolDocsMarkdown( MakeTools( unused ) ).c_str(), stdout );
            return 0;
        }
        else if( a == "--version" || a == "-V" )
        {
            std::printf( "kicadd-mcp %s\n", KICADD_VERSION );
            return 0;
        }
        else if( a == "-h" || a == "--help" )
        {
            usage();
            return 0;
        }
        else
        {
            std::fprintf( stderr, "kicadd-mcp: unknown argument %s\n", a.c_str() );
            usage();
            return 2;
        }
    }

    if( socket.empty() )
        socket = desktopSocket();

    if( stdio == httpMode )
    {
        usage();
        return 2;
    }

    if( socket.rfind( "ipc://", 0 ) != 0 && socket.rfind( "tcp://", 0 ) != 0 )
        socket = "ipc://" + socket;

    if( httpMode && http.host != "127.0.0.1" && http.host != "localhost" && http.host != "::1"
        && http.token.empty() )
    {
        std::fprintf( stderr, "kicadd-mcp: refusing to listen on %s without --token\n",
                      http.host.c_str() );
        return 2;
    }

    IPC_CLIENT  ipc( socket, timeoutMs );
    std::string err;

    if( !ipc.Connect( err ) )
    {
        std::fprintf( stderr, "kicadd-mcp: %s\n", err.c_str() );
        return 1;
    }

    // stdio: the client started kicadd-mcp on its own machine; HTTP peers only with --allow-launch
    std::vector<TOOL> tools = MakeTools( ipc, stdio || allowLaunch );

    if( stdio )
    {
        MCP_SERVER server( std::move( tools ) );
        const int  rc = RunStdio( server );
        SEARCH_SERVER::StopAll();
        return rc;
    }

    boost::asio::io_context  ioc;
    std::unique_ptr<WEB_HUB> hub;

    if( http.web )
    {
        hub = std::make_unique<WEB_HUB>( ipc, ioc );

        // Push an agent's edits to the browsers right away instead of at the next poll.
        for( TOOL& t : tools )
        {
            t.run = [run = std::move( t.run ), h = hub.get()]( const nlohmann::json& aArgs )
            {
                TOOL_RESULT r = run( aArgs );
                h->Kick();
                return r;
            };
        }
    }

    // the tools' charts to the Chart tab
    if( hub )
    {
        plot::SetSink( [h = hub.get()]( const plot::CHART& aChart, const std::string& aTool )
                       { h->PublishChart( ChartJson( aChart, aTool, WEB_HUB::MAX_CHART_POINTS ) ); } );
    }

    MCP_SERVER server( std::move( tools ) );
    int        rc = RunHttp( server, http, hub.get(), ioc );
    plot::SetSink( nullptr );
    SEARCH_SERVER::StopAll();
    return rc;
}
