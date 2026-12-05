/*
 * KiCadD: the API server's own LcscSearch handler. The parts search is board code (pcbnew
 * kiface, SQLite index), but it needs no board: the agent may search before there is one, or
 * with only a schematic open. This handler is registered by every API server (kicad-cli
 * api-server, the project manager, the standalone editors) for as long as the server runs, and
 * passes the request to pcbnew's KIFACE_KICADD_LCSC_SEARCH, loading that kiface if needed.
 *
 * Messages stay serialized here, so kicommon does not link the KiCadD protobuf code.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#pragma once

#include <api/api_handler.h>
#include <kicommon.h>

class KIWAY;

class KICOMMON_API KICADD_LCSC_RELAY : public API_HANDLER
{
public:
    explicit KICADD_LCSC_RELAY( KIWAY* aKiway );

private:
    KIWAY* m_kiway;
};
