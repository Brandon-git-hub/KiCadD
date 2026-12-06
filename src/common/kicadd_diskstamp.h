/*
 * KiCadD: what a schematic sheet / board file held when this process last read or wrote it.
 *
 * The KiCad file plugins note a file's content hash when they load or save it. Before the
 * agent saves, the handler
 * compares the file on disk with that: a file changed outside (an editor, a script) would be
 * overwritten by the in-memory copy without a word.
 *
 * Header-only: each kiface keeps its own table (the schematic plugin and handler live in
 * eeschema, the board's in pcbnew).
 */

#pragma once

#include <wx/ffile.h>
#include <wx/filename.h>
#include <wx/string.h>

#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>

namespace kicadd::diskstamp
{

/// the file's content hash, or nothing when it cannot be read
inline std::optional<size_t> HashOf( const wxString& aPath )
{
    wxFFile f( aPath, wxS( "rb" ) );

    if( !f.IsOpened() )
        return std::nullopt;

    std::string data;
    char        buf[65536];
    size_t      n;

    while( ( n = f.Read( buf, sizeof( buf ) ) ) > 0 )
        data.append( buf, n );

    if( f.Error() )
        return std::nullopt;

    return std::hash<std::string>()( data );
}


inline wxString Key( const wxString& aPath )
{
    wxFileName fn( aPath );
    fn.Normalize( wxPATH_NORM_DOTS | wxPATH_NORM_ABSOLUTE | wxPATH_NORM_TILDE );
    return fn.GetFullPath();
}


struct TABLE
{
    std::mutex                 lock;
    std::map<wxString, size_t> hashes;
};


inline TABLE& Table()
{
    static TABLE t;
    return t;
}


/// a file was read from or written to aPath
inline void Note( const wxString& aPath )
{
    if( aPath.IsEmpty() )
        return;

    std::optional<size_t> h = HashOf( aPath );
    TABLE&                t = Table();
    std::lock_guard<std::mutex> guard( t.lock );

    if( h )
        t.hashes[Key( aPath )] = *h;
    else
        t.hashes.erase( Key( aPath ) );
}


/// true when aPath on disk is not what this process last read or wrote (unknown files and
/// files that are gone are not "changed": nothing would be lost)
inline bool ChangedOnDisk( const wxString& aPath )
{
    size_t known;

    {
        TABLE&                      t = Table();
        std::lock_guard<std::mutex> guard( t.lock );
        auto                        it = t.hashes.find( Key( aPath ) );

        if( it == t.hashes.end() )
            return false;

        known = it->second;
    }

    std::optional<size_t> now = HashOf( aPath );
    return now && *now != known;
}

} // namespace kicadd::diskstamp
