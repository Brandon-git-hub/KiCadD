/*
 * KiCadD: an api-server that ends with the process it was started for.
 *
 * kicadd-mcp starts one for lcsc_search when no KiCad is open and says who it is in
 * KICADD_PARENT_PID. When that process is gone, however it went, this asks the server to stop, and
 * ends it a few seconds later when it is still busy (a download); the socket's folder, which is
 * that server's own, goes with it. Without the variable (every other api-server) nothing runs.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#pragma once

#include <atomic>
#include <memory>
#include <string>

namespace kicadd
{

class PARENT_WATCH
{
public:
    /// aSocketUrl: where the server listens ("ipc://<folder>/api.sock"); aExit is set when the parent is gone
    PARENT_WATCH( const std::string& aSocketUrl, std::atomic_bool& aExit );
    ~PARENT_WATCH();

private:
    struct IMPL;
    std::unique_ptr<IMPL> m_impl;
};

} // namespace kicadd
