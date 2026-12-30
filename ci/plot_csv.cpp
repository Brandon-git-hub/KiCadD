/*
 * The tools' chart (mcp/plot.cpp) from a CSV, for the pictures in the documents: impedance against
 * frequency, log axes, each line's highest peak marked.
 *
 * usage: plot_csv in.csv out.png "title" limit "limit's label"   (KICADD_PLOT_SCALE=2 for a document)
 * in.csv: a header with the lines' names, then f,z1,z2,...
 * build:  c++ -std=c++20 -O2 -Imcp ci/plot_csv.cpp mcp/plot.cpp -lz -o plot_csv
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include "plot.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>

using namespace kicadd::mcp;

int main( int argc, char** argv )
{
    if( argc < 6 )
    {
        std::cerr << "usage: plot_csv in.csv out.png title limit label\n";
        return 2;
    }

    std::ifstream in( argv[1] );
    std::string   line, cell;
    plot::CHART   chart;
    plot::PANEL   p;
    chart.title = argv[3];
    chart.xUnit = "Hz";
    chart.logX = p.logY = true;
    p.yUnit = "Ω";
    p.yLabel = "|Z|";
    p.limit = std::atof( argv[4] );
    p.limitLabel = argv[5];

    std::getline( in, line );
    std::stringstream head( line );
    std::getline( head, cell, ',' );

    while( std::getline( head, cell, ',' ) )
    {
        p.series.emplace_back();
        p.series.back().label = cell;
        p.series.back().color = (int) p.series.size() - 1;
    }

    while( std::getline( in, line ) )
    {
        std::stringstream row( line );
        std::getline( row, cell, ',' );
        const double f = std::atof( cell.c_str() );

        for( plot::SERIES& s : p.series )
        {
            if( !std::getline( row, cell, ',' ) )
                break;

            s.x.push_back( f );
            s.y.push_back( std::atof( cell.c_str() ) );
        }
    }

    for( const plot::SERIES& s : p.series )
    {
        size_t top = 0;

        for( size_t i = 1; i + 1 < s.y.size(); ++i )
        {
            if( s.y[i] > s.y[i - 1] && s.y[i] >= s.y[i + 1] && ( !top || s.y[i] > s.y[top] ) )
                top = i;
        }

        if( top )
            p.marks.push_back( { s.x[top], s.y[top], plot::Tick( s.y[top], "Ω" ) + " at " + plot::Tick( s.x[top], "Hz" ), s.color } );
    }

    chart.panels.push_back( std::move( p ) );
    const std::string png = plot::Png( chart );
    std::ofstream( argv[2], std::ios::binary ) << png;
    return png.empty() ? 1 : 0;
}
