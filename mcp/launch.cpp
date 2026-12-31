/*
 * KiCadD MCP - launch_kicad / close_kicad (roadmap phase 4, item 3).
 *
 * launch_kicad starts KiCad on the socket this kicadd-mcp already dials, so every other tool
 * works on it right away: the headless server (kicad-cli api-server) or the desktop: a project in
 * the KiCad project window with its PCB and Schematic Editors (KICADD_OPEN_EDITORS), a lone board
 * in pcbnew; the editors serve on KICADD_API_SOCKET. Only KiCadD's own programs, from the folder
 * kicadd-mcp is in (or its build tree), never a command given by the caller. Refused while
 * something answers on the socket already.
 *
 * close_kicad stops the KiCad started here (nothing else: a server or editor started some
 * other way is the user's), refused while the board or the schematic has unsaved changes
 * unless discard.
 *
 * In HTTP mode both refuse unless kicadd-mcp was started with --allow-launch.
 *
 * SEARCH_SERVER (lcsc_search with no KiCad open) is at the end: a server that must not outlive
 * kicadd-mcp, unlike launch_kicad's.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include "tools.h"
#include "ipc_client.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <set>
#include <thread>

#include <kicadd/board.pb.h>
#include <kicadd/schematic.pb.h>

#if defined( _WIN32 )
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

#if defined( __APPLE__ )
#include <mach-o/dyld.h>
#endif

using json = nlohmann::json;
namespace fs = std::filesystem;
namespace kb = kicadd::board;
namespace ks = kicadd::schematic;

namespace kicadd::mcp
{

namespace
{

TOOL_RESULT fail( const std::string& aMsg ) { return { aMsg, true }; }


fs::path toPath( const std::string& aUtf8 )
{
#ifdef _WIN32
    return fs::path( std::u8string( aUtf8.begin(), aUtf8.end() ) );
#else
    return fs::path( aUtf8 );
#endif
}


std::string fromPath( const fs::path& aPath )
{
    std::u8string s = aPath.u8string();
    return std::string( s.begin(), s.end() );
}


#if defined( _WIN32 )
const char* EXE = ".exe";
#else
const char* EXE = "";
#endif


fs::path selfDir()
{
#if defined( _WIN32 )
    std::wstring buf( 32768, L'\0' );
    DWORD        n = GetModuleFileNameW( nullptr, buf.data(), (DWORD) buf.size() );
    buf.resize( n );
    return fs::path( buf ).parent_path();
#elif defined( __APPLE__ )
    char     buf[4096];
    uint32_t size = sizeof buf;

    if( _NSGetExecutablePath( buf, &size ) == 0 )
        return fs::weakly_canonical( fs::path( buf ) ).parent_path();

    return {};
#else
    std::error_code ec;
    return fs::read_symlink( "/proc/self/exe", ec ).parent_path();
#endif
}


/// KiCadD's programs next to kicadd-mcp: a build tree (BUILD/kicad/kicad-cli, BUILD/pcbnew/pcbnew,
/// run with KICAD_RUN_FROM_BUILD_DIR) or an installed / portable folder (bin/).
struct PROGRAMS
{
    fs::path cli, pcbnew, kicad;
    bool     buildTree = false;
};


PROGRAMS findPrograms()
{
    PROGRAMS        p;
    fs::path        dir = selfDir();
    std::error_code ec;

    if( fs::is_regular_file( dir / "kicad" / ( std::string( "kicad-cli" ) + EXE ), ec ) )
    {
        p.cli = dir / "kicad" / ( std::string( "kicad-cli" ) + EXE );
        p.pcbnew = dir / "pcbnew" / ( std::string( "pcbnew" ) + EXE );
        p.kicad = dir / "kicad" / ( std::string( "kicad" ) + EXE );
        p.buildTree = true;
    }
    else
    {
        p.cli = dir / ( std::string( "kicad-cli" ) + EXE );
        p.pcbnew = dir / ( std::string( "pcbnew" ) + EXE );
        p.kicad = dir / ( std::string( "kicad" ) + EXE );
#if defined( __APPLE__ )
        // KiCad.app/Contents/MacOS holds kicad, kicad-cli and kicadd-mcp; the PCB Editor is its
        // own bundle in KiCad.app/Contents/Applications
        p.pcbnew = dir.parent_path() / "Applications" / "pcbnew.app" / "Contents" / "MacOS" / "pcbnew";
#endif
    }

    return p;
}


/// the socket's file path (ipc://PATH); empty for tcp://
std::string socketPath( const IPC_CLIENT& aIpc )
{
    const std::string& url = aIpc.Url();
    return url.rfind( "ipc://", 0 ) == 0 ? url.substr( 6 ) : std::string();
}


bool transportError( const std::string& aErr )
{
    return aErr.starts_with( "send to KiCad failed" ) || aErr.starts_with( "receive from KiCad failed" )
           || aErr.starts_with( "IPC client not connected" ) || aErr.starts_with( "no KiCad is running here" );
}


/// Is a KiCad answering on the socket? aFile: its board (empty: none open)
bool answering( IPC_CLIENT& aIpc, std::string& aFile )
{
#if !defined( _WIN32 )
    // no socket file: nobody listens (and no 5 s send timeout to wait out)
    std::error_code ec;

    if( std::string s = socketPath( aIpc ); !s.empty() && !fs::exists( toPath( s ), ec ) )
        return false;
#endif

    kb::BoardSummaryResponse r;
    std::string              err;

    if( aIpc.Call( kb::GetBoardSummary(), r, err ) )
    {
        aFile = r.file();
        return true;
    }

    aFile.clear();
    return !transportError( err );
}


std::string tail( const fs::path& aLog, size_t aBytes = 1200 )
{
    std::ifstream in( aLog, std::ios::binary );
    std::string   s( ( std::istreambuf_iterator<char>( in ) ), std::istreambuf_iterator<char>() );

    if( s.size() > aBytes )
        s = "..." + s.substr( s.size() - aBytes );

    while( !s.empty() && ( s.back() == '\n' || s.back() == '\r' ) )
        s.pop_back();

    return s;
}


struct CHILD
{
#if defined( _WIN32 )
    HANDLE process = nullptr;
    HANDLE job = nullptr;     ///< a search server's: Windows ends it when this handle is closed
    DWORD  pid = 0;
#else
    pid_t  pid = 0;
#endif
    std::string mode;     ///< "server" / "desktop"
    std::string project;
    fs::path    log;
    fs::path    lockDir;                 ///< the project's folder
    std::set<std::string> locksBefore;   ///< its ~*.lck files before this KiCad started

    bool running() const
    {
#if defined( _WIN32 )
        return process && WaitForSingleObject( process, 0 ) == WAIT_TIMEOUT;
#else
        return pid > 0 && kill( pid, 0 ) == 0;
#endif
    }

    /// reap it when it has exited; the exit code, or -1 while it runs
    int exited()
    {
#if defined( _WIN32 )
        DWORD code = 0;

        if( !process || WaitForSingleObject( process, 0 ) == WAIT_TIMEOUT )
            return -1;

        GetExitCodeProcess( process, &code );
        return (int) code;
#else
        int status = 0;

        if( pid <= 0 )
            return 0;

        if( waitpid( pid, &status, WNOHANG ) == 0 )
            return -1;

        pid = 0;
        return WIFEXITED( status ) ? WEXITSTATUS( status ) : 128 + WTERMSIG( status );
#endif
    }

    unsigned long id() const { return (unsigned long) pid; }

    void forget()
    {
#if defined( _WIN32 )
        if( process )
            CloseHandle( process );

        if( job )
            CloseHandle( job );

        process = nullptr;
        job = nullptr;
#endif
        pid = 0;
        mode.clear();
    }
};


struct STATE
{
    bool  allowed = false;
    CHILD child;
};


#if defined( _WIN32 )
std::wstring widen( const std::string& aUtf8 )
{
    if( aUtf8.empty() )
        return {};

    int          n = MultiByteToWideChar( CP_UTF8, 0, aUtf8.data(), (int) aUtf8.size(), nullptr, 0 );
    std::wstring w( n, L'\0' );
    MultiByteToWideChar( CP_UTF8, 0, aUtf8.data(), (int) aUtf8.size(), w.data(), n );
    return w;
}


std::wstring quoteArg( const std::wstring& aArg )
{
    // CommandLineToArgvW rules
    std::wstring out = L"\"";
    size_t       slashes = 0;

    for( wchar_t c : aArg )
    {
        if( c == L'\\' )
        {
            slashes++;
            continue;
        }

        if( c == L'"' )
            out.append( slashes * 2 + 1, L'\\' );
        else
            out.append( slashes, L'\\' );

        slashes = 0;
        out += c;
    }

    out.append( slashes * 2, L'\\' );
    return out + L"\"";
}
#endif


/// Start aArgv[0], output to aLog, with aSet added to and aUnset taken out of the environment.
/// Detached from this process (own session / no console), or aTied: ended with it (Windows: a job
/// object the system closes with us; elsewhere the server watches KICADD_PARENT_PID)
bool spawn( CHILD& aChild, const std::vector<std::string>& aArgv, const std::vector<std::pair<std::string, std::string>>& aSet,
            const std::vector<std::string>& aUnset, const fs::path& aLog, bool aGui, std::string& aErr, bool aTied = false )
{
#if defined( _WIN32 )
    // the child inherits this process's environment: change it for the call, then put it back
    std::vector<std::pair<std::wstring, std::optional<std::wstring>>> saved;

    auto save = [&]( const std::string& k )
    {
        std::wstring key = widen( k );
        DWORD        n = GetEnvironmentVariableW( key.c_str(), nullptr, 0 );
        std::optional<std::wstring> v;

        if( n > 0 )
        {
            std::wstring buf( n, L'\0' );
            buf.resize( GetEnvironmentVariableW( key.c_str(), buf.data(), n ) );
            v = buf;
        }

        saved.push_back( { key, v } );
    };

    for( const std::string& k : aUnset )
    {
        save( k );
        SetEnvironmentVariableW( widen( k ).c_str(), nullptr );
    }

    for( const auto& kv : aSet )
        save( kv.first );

    for( const auto& [k, v] : aSet )
        SetEnvironmentVariableW( widen( k ).c_str(), widen( v ).c_str() );

    std::wstring cmd;

    for( const std::string& a : aArgv )
        cmd += ( cmd.empty() ? L"" : L" " ) + quoteArg( widen( a ) );

    SECURITY_ATTRIBUTES sa{ sizeof sa, nullptr, TRUE };
    HANDLE log = CreateFileW( aLog.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr );
    STARTUPINFOW        si{};
    PROCESS_INFORMATION pi{};
    si.cb = sizeof si;

    if( log != INVALID_HANDLE_VALUE )
    {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = nullptr;
        si.hStdOutput = log;
        si.hStdError = log;
    }

    BOOL ok = CreateProcessW( aArgv[0].empty() ? nullptr : widen( aArgv[0] ).c_str(), cmd.data(), nullptr, nullptr,
                              log != INVALID_HANDLE_VALUE, ( aGui ? 0 : CREATE_NO_WINDOW ) | CREATE_NEW_PROCESS_GROUP | ( aTied ? CREATE_SUSPENDED : 0 ),
                              nullptr, nullptr, &si, &pi );
    DWORD lastError = GetLastError();

    // the environment of this process back as it was
    for( auto it = saved.rbegin(); it != saved.rend(); ++it )
        SetEnvironmentVariableW( it->first.c_str(), it->second ? it->second->c_str() : nullptr );

    if( log != INVALID_HANDLE_VALUE )
        CloseHandle( log );

    if( !ok )
    {
        aErr = "CreateProcess failed (error " + std::to_string( lastError ) + ")";
        return false;
    }

    if( aTied )
    {
        // in the job before it runs a line; when that fails the server's own watch is left
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        aChild.job = CreateJobObjectW( nullptr, nullptr );

        if( aChild.job
            && !( SetInformationJobObject( aChild.job, JobObjectExtendedLimitInformation, &limits, sizeof limits )
                  && AssignProcessToJobObject( aChild.job, pi.hProcess ) ) )
        {
            CloseHandle( aChild.job );
            aChild.job = nullptr;
        }

        ResumeThread( pi.hThread );
    }

    CloseHandle( pi.hThread );
    aChild.process = pi.hProcess;
    aChild.pid = pi.dwProcessId;
    return true;
#else
    (void) aGui;
    std::vector<std::string> env;

    for( char** e = environ; e && *e; ++e )
    {
        std::string kv = *e;
        std::string k = kv.substr( 0, kv.find( '=' ) );
        bool        drop = std::find( aUnset.begin(), aUnset.end(), k ) != aUnset.end();

        for( const auto& s : aSet )
            drop = drop || s.first == k;

        if( !drop )
            env.push_back( kv );
    }

    for( const auto& [k, v] : aSet )
        env.push_back( k + "=" + v );

    std::vector<char*> argv, envp;

    for( const std::string& a : aArgv )
        argv.push_back( const_cast<char*>( a.c_str() ) );

    for( const std::string& e : env )
        envp.push_back( const_cast<char*>( e.c_str() ) );

    argv.push_back( nullptr );
    envp.push_back( nullptr );

    posix_spawn_file_actions_t fa;
    posix_spawnattr_t          attr;
    posix_spawn_file_actions_init( &fa );
    posix_spawnattr_init( &attr );
    posix_spawn_file_actions_addopen( &fa, 0, "/dev/null", O_RDONLY, 0 );
    posix_spawn_file_actions_addopen( &fa, 1, aLog.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644 );
    posix_spawn_file_actions_adddup2( &fa, 1, 2 );

    // its own session: a Ctrl-C or hangup meant for kicadd-mcp's client is not passed on
#ifdef POSIX_SPAWN_SETSID
    if( !aTied )
        posix_spawnattr_setflags( &attr, POSIX_SPAWN_SETSID );
#endif

    pid_t pid = 0;
    int   rv = posix_spawn( &pid, argv[0], &fa, &attr, argv.data(), envp.data() );
    posix_spawn_file_actions_destroy( &fa );
    posix_spawnattr_destroy( &attr );

    if( rv != 0 )
    {
        aErr = std::string( "posix_spawn failed: " ) + std::strerror( rv );
        return false;
    }

    aChild.pid = pid;
    return true;
#endif
}


/// KiCad's lock files in a folder (~<file>.lck, one per open board / schematic / project).
std::set<std::string> lockFiles( const fs::path& aDir )
{
    std::set<std::string> out;
    std::error_code       ec;

    if( aDir.empty() )
        return out;

    for( const auto& e : fs::directory_iterator( aDir, ec ) )
    {
        const std::string name = fromPath( e.path().filename() );

        if( name.size() > 5 && name[0] == '~' && name.compare( name.size() - 4, 4, ".lck" ) == 0 )
            out.insert( name );
    }

    return out;
}


std::string joinNames( const std::set<std::string>& aNames )
{
    std::string s;

    for( const std::string& n : aNames )
        s += ( s.empty() ? "" : ", " ) + n;

    return s;
}


void terminate( CHILD& aChild, int aGraceMs )
{
#if defined( _WIN32 )
    (void) aGraceMs;
    TerminateProcess( aChild.process, 1 );
    WaitForSingleObject( aChild.process, 10000 );
#else
    // the server stops on SIGTERM (it saves nothing); the editor is ended the same way: the
    // decision about its unsaved changes was taken before (discard)
    kill( aChild.pid, SIGTERM );

    for( int waited = 0; waited < aGraceMs; waited += 100 )
    {
        if( aChild.exited() >= 0 )
            return;

        std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
    }

    kill( aChild.pid, SIGKILL );
    waitpid( aChild.pid, nullptr, 0 );
#endif
}


std::string notAllowed()
{
    return "not allowed: this kicadd-mcp serves HTTP and was started without --allow-launch (starting and stopping "
           "programs on the server is off by default there); start it with --allow-launch, or run KiCad yourself";
}


std::string what( IPC_CLIENT& aIpc )
{
    std::string file;

    if( !answering( aIpc, file ) )
        return {};

    return file.empty() ? std::string( "no board open" ) : fromPath( toPath( file ).filename() );
}


TOOL_RESULT launch( IPC_CLIENT& aIpc, STATE& aState, const json& a )
{
    if( !aState.allowed )
        return fail( notAllowed() );

    const std::string mode = a.value( "mode", std::string( "server" ) );

    if( mode != "server" && mode != "desktop" )
        return fail( "mode: \"server\" (headless kicad-cli api-server) or \"desktop\" (the editors, for a user to watch)" );

    const std::string sock = socketPath( aIpc );

    if( sock.empty() )
        return fail( "kicadd-mcp dials " + aIpc.Url() + ": KiCad serves only ipc:// sockets, so nothing can be started for it" );

    // the KiCad started here is still up
    if( aState.child.exited() < 0 && !aState.child.mode.empty() )
    {
        return fail( "already running: the " + aState.child.mode + " started here (pid " + std::to_string( aState.child.id() )
                     + ", " + ( what( aIpc ).empty() ? "not answering" : what( aIpc ) )
                     + "); project {open} switches the server's board, close_kicad stops it" );
    }

    aState.child.forget();

    if( std::string open = what( aIpc ); !open.empty() )
    {
        return fail( "a KiCad already answers on " + sock + " (" + open
                     + ") and every tool works on it; it was not started here, so close it where it was started "
                       "(project {open} switches a server's board)" );
    }

    // the project: a folder (its one .kicad_pro), a .kicad_pro, .kicad_pcb or .kicad_sch
    fs::path        project, board, sch, pro;
    std::error_code ec;

    if( a.contains( "path" ) && a["path"].is_string() && !a["path"].get<std::string>().empty() )
    {
        project = toPath( a["path"].get<std::string>() );

        if( !project.is_absolute() )
            return fail( "path must be absolute (on the server): " + fromPath( project ) );

        if( fs::is_directory( project, ec ) )
        {
            std::vector<fs::path> pros;

            for( const auto& e : fs::directory_iterator( project, ec ) )
            {
                if( e.path().extension() == ".kicad_pro" )
                    pros.push_back( e.path() );
            }

            if( pros.size() != 1 )
                return fail( fromPath( project ) + " has " + std::to_string( pros.size() ) + " .kicad_pro files: give the one to open" );

            project = pros[0];
        }

        const fs::path ext = project.extension();

        if( ext != ".kicad_pro" && ext != ".kicad_pcb" && ext != ".kicad_sch" )
            return fail( "path: a project folder, .kicad_pro, .kicad_pcb or .kicad_sch" );

        if( !fs::is_regular_file( project, ec ) )
            return fail( "no such file: " + fromPath( project ) + ( ext == ".kicad_pro" ? " (project {new} makes one)" : "" ) );

        board = fs::path( project ).replace_extension( ".kicad_pcb" );

        if( !fs::is_regular_file( board, ec ) )
            board.clear();

        sch = fs::path( project ).replace_extension( ".kicad_sch" );

        if( !fs::is_regular_file( sch, ec ) )
            sch.clear();

        pro = fs::path( project ).replace_extension( ".kicad_pro" );

        if( !fs::is_regular_file( pro, ec ) )
            pro.clear();
    }

    // desktop: with a project, the KiCad project window opens its PCB and Schematic Editors in one
    // process, so board and schematic tools are both served; a lone board opens in pcbnew alone
    const bool manager = mode == "desktop" && !pro.empty();

    if( manager && board.empty() && sch.empty() )
        return fail( "desktop: " + fromPath( pro.filename() ) + " has no .kicad_pcb or .kicad_sch to open" );

    if( mode == "desktop" && !manager && board.empty() )
        return fail( "desktop: needs a project (.kicad_pro, its board and schematic open in the editors) or a .kicad_pcb" );

#if !defined( _WIN32 ) && !defined( __APPLE__ )
    if( mode == "desktop" && !std::getenv( "DISPLAY" ) && !std::getenv( "WAYLAND_DISPLAY" ) )
        return fail( "desktop: no display here (DISPLAY / WAYLAND_DISPLAY unset); mode=\"server\" runs without one" );
#endif

    PROGRAMS progs = findPrograms();
    fs::path exe = mode == "server" ? progs.cli : manager ? progs.kicad : progs.pcbnew;

    if( !fs::is_regular_file( exe, ec ) )
        return fail( "not found: " + fromPath( exe ) + " (launch_kicad starts only KiCadD's own programs, next to kicadd-mcp)" );

    std::vector<std::string> argv = { fromPath( exe ) };

    if( mode == "server" )
    {
        argv.insert( argv.end(), { "api-server", "--socket", sock } );

        if( !project.empty() )
            argv.push_back( fromPath( project ) );
    }
    else
    {
        argv.push_back( fromPath( manager ? pro : board ) );
    }

    fs::path sockFile = toPath( sock );
    fs::create_directories( sockFile.parent_path(), ec );

#if !defined( _WIN32 )
    // nobody answers there (checked above): a leftover file from a killed KiCad would send the
    // new one to api-<pid>.sock when another KiCad holds the folder's api.lock
    if( fs::exists( sockFile, ec ) )
        fs::remove( sockFile, ec );
#endif

    std::vector<std::pair<std::string, std::string>> set;
    std::vector<std::string>                         unset = { "KICADD_PARENT_PID" };

    if( progs.buildTree )
        set.push_back( { "KICAD_RUN_FROM_BUILD_DIR", "1" } );
    else
        unset.push_back( "KICAD_RUN_FROM_BUILD_DIR" );

    if( mode == "desktop" )
    {
        set.push_back( { "KICADD_API_SOCKET", sock } );
        unset.push_back( "KICADD_NO_API" );

        if( manager )
            set.push_back( { "KICADD_OPEN_EDITORS", "sch,pcb" } );
        else
            unset.push_back( "KICADD_OPEN_EDITORS" );
    }

    fs::path    log = sockFile.parent_path() / ( "kicadd-" + mode + ".log" );
    std::string err;
    CHILD       child;

    // the locks there now are not this KiCad's: close_kicad leaves them alone
    child.lockDir = project.empty() ? fs::path() : project.parent_path();
    child.locksBefore = lockFiles( child.lockDir );

    if( !spawn( child, argv, set, unset, log, mode == "desktop", err ) )
        return fail( "could not start " + fromPath( exe ) + ": " + err );

    child.mode = mode;
    child.project = fromPath( project );
    child.log = log;

    // until it answers (with the board loaded)
    const double waitS = std::clamp( a.value( "wait_s", mode == "desktop" ? 120.0 : 60.0 ), 5.0, 600.0 );
    const auto   t0 = std::chrono::steady_clock::now();
    const auto   deadline = t0 + std::chrono::milliseconds( (int) ( waitS * 1000 ) );
    std::string  file;
    bool         up = false;

    while( std::chrono::steady_clock::now() < deadline )
    {
        if( int code = child.exited(); code >= 0 )
        {
            child.forget();
            std::string t = tail( log );
            return fail( "the " + mode + " exited (code " + std::to_string( code ) + ") before answering; log " + fromPath( log )
                         + ( t.empty() ? std::string() : ":\n" + t ) );
        }

        // the project window: its Schematic Editor too (it opens first, the PCB Editor after)
        auto schLoaded = [&]()
        {
            ks::SchSummary r;
            std::string    e;
            return aIpc.Call( ks::GetSchSummary(), r, e ) && !r.file().empty();
        };

        if( answering( aIpc, file ) && ( board.empty() || !file.empty() ) && ( !manager || sch.empty() || schLoaded() ) )
        {
            up = true;
            break;
        }

        std::this_thread::sleep_for( std::chrono::milliseconds( 300 ) );
    }

    const double took = std::chrono::duration<double>( std::chrono::steady_clock::now() - t0 ).count();
    char         secs[32];
    std::snprintf( secs, sizeof secs, "%.1f", took );
    aState.child = child;

    std::string out = "started the " + std::string( manager ? "desktop (KiCad project window, PCB and Schematic Editors)" : mode == "desktop" ? "desktop (PCB editor)" : mode ) + " (pid " + std::to_string( child.id() ) + ") on " + sock;

    if( !up )
    {
        return fail( out + ", but it has not answered in " + secs + " s (still running; log " + fromPath( log )
                     + "): try board_summary later, close_kicad stops it" );
    }

    out += " in " + std::string( secs ) + " s; log " + fromPath( log ) + "\n";

    // what is open: the board's summary, and whether there is a schematic
    kb::BoardSummaryResponse r;

    if( aIpc.Call( kb::GetBoardSummary(), r, err ) && !r.file().empty() )
    {
        out += "board " + fromPath( toPath( r.file() ).filename() ) + ": " + std::to_string( r.footprints() ) + " footprints, "
               + std::to_string( r.nets() ) + " nets, " + std::to_string( r.copper_layers() ) + " copper layers\n";
    }
    else if( mode == "server" )
    {
        out += "no board open (project {open} / {new})\n";
    }

    ks::SchSummary schSum;

    if( ( mode == "server" || manager ) && aIpc.Call( ks::GetSchSummary(), schSum, err ) && !schSum.file().empty() )
        out += "schematic " + fromPath( toPath( schSum.file() ).filename() ) + ": " + std::to_string( schSum.symbols_size() ) + " symbols\n";

    if( mode == "desktop" && !manager )
        out += "board tools only: a lone .kicad_pcb opens in the PCB editor alone, sch_* are not served\n";

    return { out };
}


TOOL_RESULT close( IPC_CLIENT& aIpc, STATE& aState, const json& a )
{
    if( !aState.allowed )
        return fail( notAllowed() );

    const bool  discard = a.value( "discard", false );
    CHILD&      child = aState.child;
    std::string open = what( aIpc );

    if( child.mode.empty() || child.exited() >= 0 )
    {
        child.forget();

        if( open.empty() )
            return fail( "nothing to close: no KiCad answers on " + aIpc.Url() );

        return fail( "the KiCad on " + aIpc.Url() + " (" + open
                     + ") was not started by launch_kicad here: close it where it was started (the desktop "
                       "editor: the user closes it)" );
    }

    // unsaved work: board and schematic
    std::string              err, unsaved;
    kb::HistoryResponse      history;
    ks::SchSummary           sch;
    bool                     boardDirty = false, schDirty = false;

    if( !open.empty() )
    {
        boardDirty = aIpc.Call( kb::GetHistory(), history, err ) && history.modified();
        schDirty = aIpc.Call( ks::GetSchSummary(), sch, err ) && sch.modified();
    }

    if( ( boardDirty || schDirty ) && !discard )
    {
        if( boardDirty )
            unsaved += "\nthe board (" + open + ") has unsaved changes: save_board" + UnsavedBoardChanges( aIpc );

        if( schDirty )
            unsaved += "\nthe schematic (" + fromPath( toPath( sch.file() ).filename() ) + ") has unsaved changes: sch_save";

        return fail( "not closed: save first, or discard=true to drop the changes" + unsaved );
    }

    const std::string mode = child.mode;
    const unsigned long pid = child.id();
    terminate( child, mode == "desktop" ? 5000 : 15000 );

#if !defined( _WIN32 )
    // a killed KiCad leaves its socket file behind
    std::error_code ec;

    if( std::string s = socketPath( aIpc ); !s.empty() )
    {
        // and its change notifications' socket (<socket>.ev)
        for( const std::string& f : { s, s + ".ev" } )
        {
            if( fs::exists( toPath( f ), ec ) )
                fs::remove( toPath( f ), ec );
        }
    }
#endif

    // KiCad removes its lock files when it exits by itself, not when ended (TerminateProcess on
    // Windows): the ones that came with this KiCad go too, or the next edit of the files (or the
    // next launch) meets "file is locked"
    std::set<std::string> removed;
    std::error_code       lockEc;

    for( const std::string& name : lockFiles( child.lockDir ) )
    {
        if( !child.locksBefore.count( name ) && fs::remove( child.lockDir / toPath( name ), lockEc ) )
            removed.insert( name );
    }

    const std::set<std::string> others = child.locksBefore;
    child.forget();

    std::string out = "closed the " + mode + " (pid " + std::to_string( pid ) + ")";

    if( !removed.empty() )
        out += "; its lock files removed (" + joinNames( removed ) + ")";

    if( !others.empty() )
        out += "; lock files from before it started left as they are (" + joinNames( others ) + ")";

    if( boardDirty || schDirty )
        out += std::string( "; unsaved changes dropped (" ) + ( boardDirty ? "board" : "" )
               + ( boardDirty && schDirty ? ", " : "" ) + ( schDirty ? "schematic" : "" ) + ")";

    return { out + "; launch_kicad starts one again\n" };
}

} // namespace


void AddLaunchTools( std::vector<TOOL>& aTools, IPC_CLIENT& aIpc, bool aAllowed )
{
    auto state = std::make_shared<STATE>();
    state->allowed = aAllowed;

    json launchSchema = { { "type", "object" },
                          { "properties",
                            { { "mode", { { "type", "string" }, { "enum", { "server", "desktop" } } } },
                              { "path", { { "type", "string" }, { "description", "absolute: folder, .kicad_pro, .kicad_pcb or .kicad_sch" } } },
                              { "wait_s", { { "type", "number" } } } } } };

    aTools.push_back( { "launch_kicad",
                        "Start KiCad for the agent on the socket kicadd-mcp uses, so every tool works on it at once: "
                        "mode \"server\" (default: headless kicad-cli api-server; path optional, project {new} / {open} "
                        "after) or \"desktop\" (for a user to watch and edit too; needs a display: a project opens in the "
                        "KiCad project window with its PCB and Schematic Editors, board and sch_* tools both; a "
                        ".kicad_pcb with no .kicad_pro opens in the PCB editor alone, board tools only). path: a project folder (its one .kicad_pro), .kicad_pro, .kicad_pcb or .kicad_sch, "
                        "absolute on the server. Waits until it answers (wait_s, default 60 / 120 for the desktop) and "
                        "returns what is open and the log file. Refused while a KiCad already answers there. Only "
                        "KiCadD's own programs next to kicadd-mcp. HTTP mode: only with --allow-launch.", json::object(), [&aIpc, state]( const json& a ) { return launch( aIpc, *state, a ); }, "", std::vector<params::PARAM>{
                              params::Enum( "mode", { "server", "desktop" } ),
                              params::String( "path", "absolute: folder, .kicad_pro, .kicad_pcb or .kicad_sch" ),
                              params::Number( "wait_s" ).Unit( "s" ).Range( 0 ) }} );

    json closeSchema = { { "type", "object" }, { "properties", { { "discard", { { "type", "boolean" } } } } } };

    aTools.push_back( { "close_kicad",
                        "Stop the KiCad that launch_kicad started (server or desktop editor); one started any other way "
                        "is left alone (refused). Refused while the board or the schematic has unsaved changes (listed, "
                        "with board_diff) unless discard=true. HTTP mode: only with --allow-launch.", json::object(), [&aIpc, state]( const json& a ) { return close( aIpc, *state, a ); }, "", std::vector<params::PARAM>{
                              params::Boolean( "discard" ) }} );
}


// --- the search server ---------------------------------------------------------------------

namespace
{

const char* SEARCH_DIR = "kicadd-search-";   // <temp>/kicadd-search-<kicadd-mcp's pid>

unsigned long selfPid()
{
#if defined( _WIN32 )
    return GetCurrentProcessId();
#else
    return (unsigned long) getpid();
#endif
}


/// Is there no process aPid? Unsure (no rights to ask): false.
bool noProcess( unsigned long aPid )
{
#if defined( _WIN32 )
    HANDLE h = OpenProcess( SYNCHRONIZE, FALSE, (DWORD) aPid );

    if( !h )
        return GetLastError() == ERROR_INVALID_PARAMETER;

    const bool ended = WaitForSingleObject( h, 0 ) == WAIT_OBJECT_0;
    CloseHandle( h );
    return ended;
#else
    return kill( (pid_t) aPid, 0 ) != 0 && errno == ESRCH;
#endif
}


fs::path tempDir()
{
    std::error_code ec;
    fs::path        dir = fs::temp_directory_path( ec );

#if !defined( _WIN32 )
    // a socket's path holds ~100 bytes ("/kicadd-search-1234567890/api.sock.ev" is 37 of them)
    if( ec || dir.native().size() > 60 )
        dir = "/tmp";
#endif

    return dir;
}


std::string socketUrl( const fs::path& aDir )
{
    return "ipc://" + fromPath( aDir / "api.sock" );
}


/// The folders search servers left behind (kicadd-mcp killed, on Windows its log stays): one goes
/// when its kicadd-mcp is gone and nobody listens in it. Not sure: it stays.
void sweepSearchDirs( const fs::path& aTemp )
{
    std::error_code ec;

    for( const auto& e : fs::directory_iterator( aTemp, ec ) )
    {
        const std::string name = fromPath( e.path().filename() );

        if( !name.starts_with( SEARCH_DIR ) || !e.is_directory( ec ) || e.is_symlink( ec ) )
            continue;

        const std::string no = name.substr( std::strlen( SEARCH_DIR ) );

        if( no.empty() || no.size() > 10 || no.find_first_not_of( "0123456789" ) != std::string::npos )
            continue;

        const unsigned long pid = std::stoul( no );

        if( pid == selfPid() || !noProcess( pid ) )
            continue;

#if !defined( _WIN32 )
        // no socket in it: one just being made in another container that shares this folder looks
        // the same, so only an old one goes
        if( !fs::exists( e.path() / "api.sock", ec ) )
        {
            const auto made = fs::last_write_time( e.path(), ec );

            if( ec || fs::file_time_type::clock::now() - made < std::chrono::hours( 1 ) )
                continue;
        }
#endif

        if( !IPC_CLIENT::Listening( socketUrl( e.path() ) ) )
            fs::remove_all( e.path(), ec );
    }
}

} // namespace


struct SEARCH_SERVER::IMPL
{
    IPC_CLIENT&                 main;
    bool                        allowed;
    std::mutex                  mutex;     ///< everything below; held while one starts, so a second search waits for it
    std::condition_variable     wake;
    CHILD                       child;
    fs::path                    dir;
    std::shared_ptr<IPC_CLIENT> client;
    int                         using_ = 0;
    std::chrono::steady_clock::time_point last;
    std::chrono::seconds        idle{ 600 };
    std::thread                 watch;
    bool                        quit = false;

    IMPL( IPC_CLIENT& aIpc, bool aAllowed ) : main( aIpc ), allowed( aAllowed )
    {
        // (for the tests)
        if( const char* s = std::getenv( "KICADD_SEARCH_IDLE_S" ); s && std::atoi( s ) > 0 )
            idle = std::chrono::seconds( std::atoi( s ) );
    }

    bool up() { return client && child.exited() < 0; }

    /// (mutex held)
    void stop()
    {
        client.reset();

        if( !child.mode.empty() && child.exited() < 0 )
            terminate( child, 3000 );

        child.forget();

        if( !dir.empty() )
        {
            // (Windows: an ended process's log may be held a moment longer)
            std::error_code ec;

            for( int i = 0; i < 40; i++ )
            {
                fs::remove_all( dir, ec );

                if( !fs::exists( dir, ec ) )
                    break;

                std::this_thread::sleep_for( std::chrono::milliseconds( 50 ) );
            }

            dir.clear();
        }
    }

    /// for good: no other is started
    void end()
    {
        {
            std::lock_guard<std::mutex> lock( mutex );
            quit = true;
            allowed = false;
            stop();
        }

        wake.notify_all();

        if( watch.joinable() )
            watch.join();
    }

    /// (mutex held) false with why
    bool start( std::string& aErr )
    {
        stop();

        const PROGRAMS  progs = findPrograms();
        std::error_code ec;

        if( !fs::is_regular_file( progs.cli, ec ) )
        {
            aErr = "not found: " + fromPath( progs.cli );
            return false;
        }

        const fs::path temp = tempDir();
        sweepSearchDirs( temp );

        // made here and ours alone: a folder of that name that is there already is an earlier
        // process's with our pid (removed), or someone else's (then this fails)
        fs::path mine = temp / ( SEARCH_DIR + std::to_string( selfPid() ) );
        fs::remove_all( mine, ec );

#if defined( _WIN32 )
        const bool made = fs::create_directory( mine, ec );
#else
        const bool made = mkdir( mine.c_str(), 0700 ) == 0;
#endif

        if( !made )
        {
            aErr = "cannot make the folder " + fromPath( mine );
            return false;
        }

        dir = mine;
        const fs::path    log = dir / "search.log";
        const std::string url = socketUrl( dir );
        std::vector<std::pair<std::string, std::string>> set = { { "KICADD_PARENT_PID", std::to_string( selfPid() ) } };
        std::vector<std::string>                         unset;

        if( progs.buildTree )
            set.push_back( { "KICAD_RUN_FROM_BUILD_DIR", "1" } );
        else
            unset.push_back( "KICAD_RUN_FROM_BUILD_DIR" );

        std::string err;

        if( !spawn( child, { fromPath( progs.cli ), "api-server", "--socket", fromPath( dir / "api.sock" ) }, set, unset, log, false, err, true ) )
        {
            aErr = "could not start " + fromPath( progs.cli ) + ": " + err;
            stop();
            return false;
        }

        child.mode = "search";
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds( 60 );

        while( !IPC_CLIENT::Listening( url ) )
        {
            const int  code = child.exited();
            const bool late = std::chrono::steady_clock::now() > deadline;

            if( code >= 0 || late )
            {
                // its log is kept to look at, outside the folder that goes
                const std::string said = tail( log );
                const fs::path    kept = temp / "kicadd-search.log";
                fs::copy_file( log, kept, fs::copy_options::overwrite_existing, ec );
                aErr = ( late ? std::string( "it did not answer in 60 s" ) : "it exited (code " + std::to_string( code ) + ")" ) + "; log "
                       + fromPath( kept ) + ( said.empty() ? "" : ":\n" + said );
                stop();
                return false;
            }

            std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );
        }

        client = std::make_shared<IPC_CLIENT>( url, main.TimeoutMs() );

        if( !client->Connect( aErr ) )
        {
            stop();
            return false;
        }

        if( !watch.joinable() )
            watch = std::thread( [this] { watching(); } );

        return true;
    }

    /// ends it when it has been idle long enough, or a KiCad has come up to ask instead (two
    /// would each count their own requests against EasyEDA's rate limit)
    void watching()
    {
        std::unique_lock<std::mutex> lock( mutex );

        while( !quit )
        {
            wake.wait_for( lock, std::chrono::seconds( std::min<long long>( 2, idle.count() ) ) );

            if( quit || !client || using_ > 0 )
                continue;

            if( std::chrono::steady_clock::now() - last >= idle || mainThere() )
                stop();
        }
    }

    bool mainThere()
    {
#if !defined( _WIN32 )
        std::error_code ec;

        if( std::string s = socketPath( main ); !s.empty() && !fs::exists( toPath( s ), ec ) )
            return false;
#endif
        return IPC_CLIENT::Listening( main.Url() );
    }
};


namespace
{
std::mutex               g_searchMutex;
std::set<SEARCH_SERVER*> g_searchServers;
} // namespace


SEARCH_SERVER::SEARCH_SERVER( IPC_CLIENT& aIpc, bool aAllowed ) : m_impl( std::make_unique<IMPL>( aIpc, aAllowed ) )
{
    std::lock_guard<std::mutex> lock( g_searchMutex );
    g_searchServers.insert( this );
}


SEARCH_SERVER::~SEARCH_SERVER()
{
    {
        std::lock_guard<std::mutex> lock( g_searchMutex );
        g_searchServers.erase( this );
    }

    m_impl->end();
}


void SEARCH_SERVER::StopAll()
{
    std::lock_guard<std::mutex> lock( g_searchMutex );

    for( SEARCH_SERVER* s : g_searchServers )
        s->m_impl->end();
}


TOOL_RESULT SEARCH_SERVER::With( const std::function<TOOL_RESULT( IPC_CLIENT& )>& aUse )
{
    IMPL& m = *m_impl;

    if( m.mainThere() )
    {
        {
            std::lock_guard<std::mutex> lock( m.mutex );

            if( m.client && m.using_ == 0 )
                m.stop();
        }

        return aUse( m.main );
    }

    if( !m.allowed )
    {
        return fail( "no KiCad answers on " + m.main.Url() + ", and this kicadd-mcp serves HTTP without --allow-launch, so it "
                     "starts no search server of its own: open KiCad, or start kicadd-mcp with --allow-launch" );
    }

    std::shared_ptr<IPC_CLIENT> client;

    {
        std::lock_guard<std::mutex> lock( m.mutex );
        std::string                 err;

        if( !m.up() && !m.start( err ) )
            return fail( "no KiCad answers on " + m.main.Url() + ", and the search server could not be started: " + err );

        client = m.client;
        m.using_++;
    }

    TOOL_RESULT r;

    try
    {
        r = aUse( *client );
    }
    catch( ... )
    {
        std::lock_guard<std::mutex> lock( m.mutex );
        m.using_--;
        throw;
    }

    std::lock_guard<std::mutex> lock( m.mutex );
    m.using_--;
    m.last = std::chrono::steady_clock::now();
    return r;
}

} // namespace kicadd::mcp
