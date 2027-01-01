# KiCadD build integration.
#
# Included from KiCad's top-level CMakeLists.txt (after add_subdirectory( api )) when
# KICADD_DIR is set. Defines:
#   kicadd_proto        - static PIC library with the generated KiCadD protobuf code
#   KICADD_PCB_SRCS     - handler sources to compile into pcbnew_kiface_objects
#   KICADD_INCLUDE_DIRS - include dirs for the above

set( KICADD_PROTO_DIR ${KICADD_DIR}/proto )
set( KICADD_PROTO_SRCS kicadd/board.proto kicadd/render.proto kicadd/schematic.proto )
set( KICADD_CPP_OUT ${CMAKE_BINARY_DIR}/kicadd/cpp )

set( _kicadd_cpp )
set( _kicadd_hdr )
set( _kicadd_proto_full )

foreach( _p ${KICADD_PROTO_SRCS} )
    string( REGEX REPLACE "\\.proto$" ".pb.cc" _cc ${_p} )
    string( REGEX REPLACE "\\.proto$" ".pb.h"  _h  ${_p} )
    list( APPEND _kicadd_cpp ${KICADD_CPP_OUT}/${_cc} )
    list( APPEND _kicadd_hdr ${KICADD_CPP_OUT}/${_h} )
    list( APPEND _kicadd_proto_full ${KICADD_PROTO_DIR}/${_p} )
endforeach()

add_custom_command(
    COMMAND ${CMAKE_COMMAND} -E make_directory ${KICADD_CPP_OUT}
    COMMAND ${Protobuf_PROTOC_EXECUTABLE}
        --cpp_out=${KICADD_CPP_OUT}
        --proto_path=${KICADD_PROTO_DIR}
        ${KICADD_PROTO_SRCS}
    WORKING_DIRECTORY ${KICADD_PROTO_DIR}
    DEPENDS ${_kicadd_proto_full}
    OUTPUT ${_kicadd_cpp} ${_kicadd_hdr}
    COMMENT "Generating KiCadD protobuf sources"
    )

add_library( kicadd_proto STATIC ${_kicadd_cpp} ${_kicadd_hdr} )
set_target_properties( kicadd_proto PROPERTIES POSITION_INDEPENDENT_CODE ON )
target_include_directories( kicadd_proto PUBLIC ${KICADD_CPP_OUT} ${Protobuf_INCLUDE_DIRS} )
target_link_libraries( kicadd_proto PUBLIC ${Protobuf_LIBRARY} )
# Generated code is not ours to lint.
target_compile_options( kicadd_proto PRIVATE -w )

set( KICADD_PCB_SRCS
    ${KICADD_DIR}/src/pcb/kicadd_handler_pcb.cpp
    ${KICADD_DIR}/src/pcb/kicadd_local_drc.cpp
    ${KICADD_DIR}/src/pcb/kicadd_render.cpp
    ${KICADD_DIR}/src/lcsc/kicadd_lcsc.cpp
    ${KICADD_DIR}/src/lcsc/kicadd_parts.cpp
    ${KICADD_DIR}/src/lcsc/kicadd_obj2wrl.cpp
    ${KICADD_DIR}/src/pcb/kicadd_lcsc_tool.cpp
    ${KICADD_DIR}/src/common/kicadd_copilot_tool.cpp
    ${KICADD_DIR}/src/common/kicadd_copilot_panel.cpp
    ${KICADD_DIR}/src/pcb/kicadd_autoplace.cpp
    ${KICADD_DIR}/src/pcb/kicadd_fab.cpp
    ${KICADD_DIR}/src/pcb/kicadd_picture.cpp
    ${KICADD_DIR}/src/pcb/kicadd_render3d.cpp
    ${KICADD_DIR}/src/pcb/kicadd_assembly.cpp
    ${KICADD_DIR}/src/pcb/kicadd_audit.cpp
    ${KICADD_DIR}/src/pcb/kicadd_refplane.cpp
    ${KICADD_DIR}/src/pcb/kicadd_slots.cpp
    ${KICADD_DIR}/src/pcb/kicadd_lengths.cpp
    ${KICADD_DIR}/src/pcb/kicadd_irdrop.cpp
    ${KICADD_DIR}/src/pcb/kicadd_xtalk.cpp
    ${KICADD_DIR}/src/pcb/kicadd_zprofile.cpp
    ${KICADD_DIR}/src/pcb/kicadd_diff.cpp
    ${KICADD_DIR}/src/pcb/kicadd_silk.cpp
    ${KICADD_DIR}/src/pcb/kicadd_fpgen.cpp
    ${KICADD_DIR}/src/pcb/kicadd_rules.cpp
    ${KICADD_DIR}/src/pcb/kicadd_setup.cpp
    ${KICADD_DIR}/src/pcb/kicadd_route.cpp
    ${KICADD_DIR}/src/pcb/kicadd_new_tracks.cpp
    ${KICADD_DIR}/src/pcb/kicadd_thermals.cpp
    ${KICADD_DIR}/src/pcb/kicadd_impedance.cpp
    ${KICADD_DIR}/src/pcb/kicadd_mouth.cpp
    ${KICADD_DIR}/src/pcb/kicadd_placement.cpp
    ${KICADD_DIR}/src/pcb/kicadd_pdn.cpp
    ${KICADD_DIR}/src/pcb/kicadd_topology.cpp
    ${KICADD_DIR}/src/common/kicadd_zcalc.cpp
    ${KICADD_DIR}/src/common/kicadd_libtable.cpp
    )
set( KICADD_INCLUDE_DIRS ${KICADD_DIR}/src ${KICADD_CPP_OUT} )
# Eigen (KiCad's thirdparty, header only) for the IR drop solver, on that one file: it is compiled
# in pcbnew_kiface_objects, which pcbnew/ defines later, so the property is set at the end
cmake_language( DEFER CALL set_source_files_properties ${KICADD_DIR}/src/pcb/kicadd_irdrop.cpp
    TARGET_DIRECTORY pcbnew_kiface_objects PROPERTIES INCLUDE_DIRECTORIES ${CMAKE_SOURCE_DIR}/thirdparty/eigen )
# eeschema kiface: LCSC symbols (M4b), reached from pcbnew through KIFACE_KICADD_LCSC_SYMBOL
set( KICADD_SCH_SRCS
    ${KICADD_DIR}/src/sch/kicadd_lcsc_sym.cpp
    ${KICADD_DIR}/src/sch/kicadd_lcsc_sch_tool.cpp
    ${KICADD_DIR}/src/sch/kicadd_handler_sch.cpp
    ${KICADD_DIR}/src/sch/kicadd_sch_render.cpp
    ${KICADD_DIR}/src/sch/kicadd_sch_svg.cpp
    ${KICADD_DIR}/src/sch/kicadd_sch_pdf.cpp
    ${KICADD_DIR}/src/sch/kicadd_sch_annotate.cpp
    ${KICADD_DIR}/src/sch/kicadd_sch_history.cpp
    ${KICADD_DIR}/src/sch/kicadd_sch_sim.cpp
    ${KICADD_DIR}/src/common/kicadd_libtable.cpp
    ${KICADD_DIR}/src/common/kicadd_copilot_tool.cpp
    ${KICADD_DIR}/src/common/kicadd_copilot_panel.cpp
    )

# Python client stubs (for tests / plugins; no SWIG anywhere).
set( KICADD_PY_OUT ${CMAKE_BINARY_DIR}/kicadd/python )
add_custom_target( kicadd_python
    COMMAND ${CMAKE_COMMAND} -E make_directory ${KICADD_PY_OUT}
    COMMAND ${Protobuf_PROTOC_EXECUTABLE}
        --python_out=${KICADD_PY_OUT}
        --proto_path=${KICADD_PROTO_DIR}
        ${KICADD_PROTO_SRCS}
    WORKING_DIRECTORY ${KICADD_PROTO_DIR}
    DEPENDS ${_kicadd_proto_full}
    COMMENT "Generating KiCadD Python protobuf stubs"
    )

# MCP server (Phase 2): a standalone IPC client of the daemon. C++ only; HTTP via Boost.Beast
# (Boost is already a KiCad dependency), JSON via KiCad's bundled nlohmann_json.
find_package( Threads REQUIRED )

set( KICADD_WEB_INDEX_CPP ${CMAKE_BINARY_DIR}/kicadd/web_index.cpp )
add_custom_command(
    OUTPUT ${KICADD_WEB_INDEX_CPP}
    COMMAND ${CMAKE_COMMAND} -DIN=${KICADD_DIR}/web/index.html -DOUT=${KICADD_WEB_INDEX_CPP}
            -P ${KICADD_DIR}/cmake/embed_web.cmake
    DEPENDS ${KICADD_DIR}/web/index.html ${KICADD_DIR}/cmake/embed_web.cmake
    COMMENT "Embedding KiCadD web view"
    )

# the kicadd skill, served as MCP resources (kicadd://skill, kicadd://skill/{section})
set( KICADD_SKILL_CPP ${CMAKE_BINARY_DIR}/kicadd/skill_md.cpp )
add_custom_command(
    OUTPUT ${KICADD_SKILL_CPP}
    COMMAND ${CMAKE_COMMAND} -DIN=${KICADD_DIR}/skills/kicadd/SKILL.md -DOUT=${KICADD_SKILL_CPP} -DVAR=KICADD_SKILL_MD
            -P ${KICADD_DIR}/cmake/embed_web.cmake
    DEPENDS ${KICADD_DIR}/skills/kicadd/SKILL.md ${KICADD_DIR}/cmake/embed_web.cmake
    COMMENT "Embedding the kicadd skill"
    )

add_executable( kicadd-mcp
    ${KICADD_WEB_INDEX_CPP}
    ${KICADD_SKILL_CPP}
    ${KICADD_DIR}/mcp/resources.cpp
    ${KICADD_DIR}/mcp/web.cpp
    ${KICADD_DIR}/mcp/main.cpp
    ${KICADD_DIR}/mcp/ipc_client.cpp
    ${KICADD_DIR}/mcp/mcp_server.cpp
    ${KICADD_DIR}/mcp/tools.cpp
    ${KICADD_DIR}/mcp/sch_tools.cpp
    ${KICADD_DIR}/mcp/sim.cpp
    ${KICADD_DIR}/mcp/bjt.cpp
    ${KICADD_DIR}/mcp/simdata.cpp
    ${KICADD_DIR}/mcp/aswitch.cpp
    ${KICADD_DIR}/mcp/params.cpp
    ${KICADD_DIR}/mcp/plot.cpp
    ${KICADD_DIR}/mcp/pdn.cpp
    ${KICADD_DIR}/mcp/reflect.cpp
    ${KICADD_DIR}/mcp/project.cpp
    ${KICADD_DIR}/mcp/launch.cpp
    ${KICADD_DIR}/mcp/tool_docs.cpp
    ${KICADD_DIR}/mcp/merged.cpp
    ${KICADD_DIR}/mcp/drc.cpp
    ${KICADD_DIR}/mcp/transports.cpp
    )
if( WIN32 )
    target_sources( kicadd-mcp PRIVATE ${KICADD_DIR}/resources/icon/kicadd-mcp.rc )   # the exe's icon
    # UTF-8 as the ANSI code page, as KiCad's programs have (merged into the linker's manifest)
    target_sources( kicadd-mcp PRIVATE ${KICADD_DIR}/resources/msw/kicadd-mcp.manifest )
elseif( APPLE )
    # installed into KiCad.app/Contents/MacOS (kicad/CMakeLists.txt, KiCadD hunk): libkiapi and
    # the Homebrew libraries are copied to Contents/Frameworks
    set_target_properties( kicadd-mcp PROPERTIES INSTALL_RPATH "@executable_path/../Frameworks" )
endif()
target_include_directories( kicadd-mcp PRIVATE ${KICADD_DIR}/mcp ${KICADD_DIR}/src ${NNG_INCLUDE_DIR} )   # src: common/ headers
target_link_libraries( kicadd-mcp PRIVATE
    kicadd_proto
    kiapi
    nlohmann_json
    Boost::boost
    Threads::Threads
    ${NNG_LIBRARY}
    ZLIB::ZLIB
    )
target_compile_features( kicadd-mcp PRIVATE cxx_std_20 )

# beta.21: schematic PDFs (pdf_open / pdf_render / pdf_find / pdf_nets, mcp/pdf.cpp) read with
# PDFium (BSD-3 + Apache-2.0). A shared library: by default the pinned prebuilt build of
# bblanchon/pdfium-binaries is downloaded (hash checked); -DPDFium_DIR=<folder with
# PDFiumConfig.cmake> takes another. KICADD_NO_PDF=ON leaves the tools out.
option( KICADD_NO_PDF "Build kicadd-mcp without the PDF schematic tools (no PDFium)" OFF )

if( NOT KICADD_NO_PDF )
    if( NOT PDFium_DIR )
        set( _kd_pdfium_tag "chromium/8206" )

        if( WIN32 )
            set( _kd_pdfium_pkg "pdfium-win-x64.tgz" )
            set( _kd_pdfium_sha "6b24b1d1247e2471ef90042546ec8500bffc3d6948b03c367bc148e87dd45489" )
        elseif( APPLE )
            set( _kd_pdfium_pkg "pdfium-mac-arm64.tgz" )
            set( _kd_pdfium_sha "ff8b91a67548f723170700a4b6ca68d4facf40c12996b503f33b7a8b440fbc45" )
        else()
            set( _kd_pdfium_pkg "pdfium-linux-x64.tgz" )
            set( _kd_pdfium_sha "d9a0530e58ba813240eb699ad47c1c699e4dd6f967941b4a76ca1e9e61f38d89" )
        endif()

        set( PDFium_DIR ${CMAKE_BINARY_DIR}/pdfium )
        set( _kd_pdfium_tgz ${CMAKE_BINARY_DIR}/${_kd_pdfium_pkg} )

        if( NOT EXISTS ${PDFium_DIR}/PDFiumConfig.cmake )
            message( STATUS "Downloading PDFium ${_kd_pdfium_tag} (${_kd_pdfium_pkg})" )
            file( DOWNLOAD "https://github.com/bblanchon/pdfium-binaries/releases/download/${_kd_pdfium_tag}/${_kd_pdfium_pkg}"
                  ${_kd_pdfium_tgz} EXPECTED_HASH SHA256=${_kd_pdfium_sha} TLS_VERIFY ON )
            file( MAKE_DIRECTORY ${PDFium_DIR} )
            file( ARCHIVE_EXTRACT INPUT ${_kd_pdfium_tgz} DESTINATION ${PDFium_DIR} )
        endif()
    endif()

    find_package( PDFium REQUIRED CONFIG PATHS ${PDFium_DIR} NO_DEFAULT_PATH )
    target_sources( kicadd-mcp PRIVATE ${KICADD_DIR}/mcp/pdf.cpp )
    target_link_libraries( kicadd-mcp PRIVATE pdfium )
    target_compile_definitions( kicadd-mcp PRIVATE KICADD_PDF=1 )

    # the library beside the program in the build tree (the tests run it from there)
    if( WIN32 )
        add_custom_command( TARGET kicadd-mcp POST_BUILD
                            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${PDFium_LIBRARY} $<TARGET_FILE_DIR:kicadd-mcp> )
    elseif( NOT APPLE )
        set_property( TARGET kicadd-mcp APPEND PROPERTY BUILD_RPATH "${PDFium_DIR}/lib" )
    endif()

    # macOS: into KiCad.app/Contents/Frameworks (kicadd-mcp's install rpath), with its licences in
    # SharedSupport. Here, before kicad/ installs kicadd-mcp and the top level relinks and signs the
    # bundle: install_runtime_deps leaves out what it cannot resolve, and @rpath/libpdfium.dylib
    # is not found until it is in Frameworks. (Windows: windows.yml copies the DLL into dist/bin.)
    if( APPLE AND OSX_BUNDLE_INSTALL_LIB_DIR )
        install( FILES ${PDFium_LIBRARY} DESTINATION ${OSX_BUNDLE_INSTALL_LIB_DIR} COMPONENT binary )
        install( FILES ${PDFium_DIR}/LICENSE DESTINATION "${OSX_BUNDLE_INSTALL_DIR}/${OSX_BUNDLE_SUP_DIR}/licenses/pdfium"
                 COMPONENT binary )
        install( DIRECTORY ${PDFium_DIR}/licenses/ DESTINATION "${OSX_BUNDLE_INSTALL_DIR}/${OSX_BUNDLE_SUP_DIR}/licenses/pdfium"
                 COMPONENT binary )
    endif()

    set( KICADD_PDFIUM_DIR ${PDFium_DIR} CACHE INTERNAL "PDFium's folder (library, LICENSE, licenses/), for packaging" )
endif()

# macOS: the licence of the charts' lettering (mcp/plot_font.inc); Windows and Linux: their workflows
if( APPLE AND OSX_BUNDLE_INSTALL_LIB_DIR )
    install( FILES ${KICADD_DIR}/resources/licenses/plot-font-OFL.txt
             DESTINATION "${OSX_BUNDLE_INSTALL_DIR}/${OSX_BUNDLE_SUP_DIR}/licenses" COMPONENT binary )
endif()

# the release this is: -DKICADD_VERSION (the tag builds pass the tag), else the tag this very commit
# has, else the version being worked on (the first heading of CHANGELOG.md) and the commit:
# "0.1.0-beta.26-dev+1a2b3c4", so a test build says which one it is (CI's checkout has no tags);
# kicadd-mcp --version and MCP serverInfo.version (with a hash of the tools)
if( NOT KICADD_VERSION )
    execute_process( COMMAND git -C "${KICADD_DIR}" describe --tags --exact-match
                     OUTPUT_VARIABLE KICADD_VERSION OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE _kd_git )

    if( NOT _kd_git EQUAL 0 OR NOT KICADD_VERSION )
        execute_process( COMMAND git -C "${KICADD_DIR}" rev-parse --short=7 HEAD
                         OUTPUT_VARIABLE _kd_sha OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE _kd_git )
        set( KICADD_VERSION "0.0.0-dev" )
        file( STRINGS "${KICADD_DIR}/CHANGELOG.md" _kd_next REGEX "^## (v[0-9]+\\.|alpha\\.|beta\\.|rc\\.)[0-9]+" LIMIT_COUNT 1 ENCODING UTF-8 )

        if( _kd_next MATCHES "^## v([0-9]+\\.[0-9]+\\.[0-9]+)" )
            set( KICADD_VERSION "${CMAKE_MATCH_1}-dev" )
        elseif( _kd_next MATCHES "^## ([a-z]+\\.[0-9]+)" )
            set( KICADD_VERSION "0.1.0-${CMAKE_MATCH_1}-dev" )
        endif()

        if( _kd_git EQUAL 0 AND _kd_sha )
            string( APPEND KICADD_VERSION "+${_kd_sha}" )
        endif()
    endif()

    string( REGEX REPLACE "^v" "" KICADD_VERSION "${KICADD_VERSION}" )
endif()

message( STATUS "KiCadD version: ${KICADD_VERSION}" )
target_compile_definitions( kicadd-mcp PRIVATE KICADD_VERSION="${KICADD_VERSION}" )
