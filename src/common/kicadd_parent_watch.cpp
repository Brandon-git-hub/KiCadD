/*
 * KiCadD: an api-server that ends with the process it was started for. See kicadd_parent_watch.h.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include <common/kicadd_parent_watch.h>

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace kicadd
{

struct PARENT_WATCH::IMPL
{
    std::thread             thread;
    std::mutex              mutex;
    std::condition_variable wake;
    bool                    quit = false;
    fs::path                dir;     ///< the socket's folder, when it is one kicadd-mcp made for this server
};


PARENT_WATCH::PARENT_WATCH( const std::string& aSocketUrl, std::atomic_bool& aExit ) :
        m_impl( std::make_unique<IMPL>() )
{
    const char*         env = std::getenv( "KICADD_PARENT_PID" );
    const unsigned long pid = env ? std::strtoul( env, nullptr, 10 ) : 0;

    if( pid == 0 )
        return;

    if( aSocketUrl.rfind( "ipc://", 0 ) == 0 )
    {
        const std::string path = aSocketUrl.substr( 6 );
        const fs::path    dir = fs::path( std::u8string( path.begin(), path.end() ) ).parent_path();
        const std::u8string mine = u8"kicadd-search-" + fs::path( std::to_string( pid ) ).u8string();

        // (only a folder with that name: never one that holds anything else)
        if( dir.filename().u8string() == mine )
            m_impl->dir = dir;
    }

    m_impl->thread = std::thread(
            [this, pid, &aExit]
            {
#ifdef _WIN32
                HANDLE parent = OpenProcess( SYNCHRONIZE, FALSE, (DWORD) pid );
                auto   gone = [&]() { return !parent || WaitForSingleObject( parent, 0 ) == WAIT_OBJECT_0; };
#else
                // our parent itself: when it goes we get another one (its pid may be reused); behind
                // a wrapper, ask for the process
                const bool direct = (unsigned long) getppid() == pid;
                auto       gone = [&]()
                {
                    return direct ? (unsigned long) getppid() != pid : kill( (pid_t) pid, 0 ) != 0 && errno == ESRCH;
                };
#endif
                std::unique_lock<std::mutex> lock( m_impl->mutex );

                while( !m_impl->quit && !gone() )
                    m_impl->wake.wait_for( lock, std::chrono::milliseconds( 500 ) );

                if( m_impl->quit )
                    return;

                aExit.store( true );

                // the main thread ends the server and then this object; busy past 3 s, it is ended here
                if( !m_impl->wake.wait_for( lock, std::chrono::seconds( 3 ), [this] { return m_impl->quit; } ) )
                {
                    std::error_code ec;

                    if( !m_impl->dir.empty() )
                        fs::remove_all( m_impl->dir, ec );

                    std::_Exit( 0 );
                }
            } );
}


PARENT_WATCH::~PARENT_WATCH()
{
    if( !m_impl->thread.joinable() )
        return;

    {
        std::lock_guard<std::mutex> lock( m_impl->mutex );
        m_impl->quit = true;
    }

    m_impl->wake.notify_all();
    m_impl->thread.join();

    std::error_code ec;

    if( !m_impl->dir.empty() )
        fs::remove_all( m_impl->dir, ec );
}

} // namespace kicadd
